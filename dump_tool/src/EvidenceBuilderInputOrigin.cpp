#include "EvidenceBuilderPrivate.h"

#include "AnalyzerScoringPolicy.h"
#include "CrashLoggerParseCore.h"
#include "MainThreadWait.h"
#include "MinidumpUtil.h"
#include "TextFormat.h"

#include <DbgHelp.h>

#include <array>
#include <charconv>

namespace skydiag::dump_tool::internal {
namespace {

// Use the walked modules for adjacency. Symbols only refine the meaning of
// an aligned frame. Do not search arbitrary text, source paths or stack scans.
std::wstring_view DumpSymbol(const AnalysisResult& r, std::size_t depth)
{
  const auto& frames = r.ShownCallstackFrames();
  if (depth >= frames.size() || depth >= r.stackwalk_primary_modules.size()) {
    return {};
  }
  const std::wstring_view frame = frames[depth];
  const auto bang = frame.find(L'!');
  if (bang == std::wstring_view::npos || !SameFile(frame.substr(0, bang), r.stackwalk_primary_modules[depth])) {
    return {};
  }
  return frame.substr(bang + 1);
}

std::wstring DumpFunction(const AnalysisResult& r, std::size_t depth)
{
  const auto symbol = DumpSymbol(r, depth);
  return minidump::WideLower(symbol.substr(0, symbol.find_first_of(L"+[(")));
}

std::wstring Function(const AnalysisResult& r, std::size_t depth)
{
  const auto local = DumpFunction(r, depth);
  if (depth >= r.matched_frame_functions.size() || r.matched_frame_functions[depth].empty()) return local;
  const auto& logged = r.matched_frame_functions[depth];
  if (!local.empty() && local != logged) {
    const auto canonical = [](std::wstring value) {
      for (const auto* tag : { L"class ", L"struct " }) {
        const std::wstring_view token(tag);
        const auto pos = value.find(token);
        if (pos != value.npos && pos && value[pos - 1] == L'<') value.erase(pos, token.size());
      }
      std::erase(value, L' ');
      return value;
    };
    if (canonical(local) != canonical(logged)) return {};
  }
  return logged;
}

bool IsArgument(std::wstring_view location)
{
  return location == L"RCX" || location == L"RDX" || location == L"R8" || location == L"R9";
}

std::uint32_t FormNumber(std::wstring_view value)
{
  if (value.size() < 3 || value.size() > 10 || !value.starts_with(L"0x")) return 0;
  const auto hex = WideToUtf8(value.substr(2));
  std::uint32_t number = 0;
  const auto end = hex.data() + hex.size();
  const auto [ptr, ec] = std::from_chars(hex.data(), end, number, 16);
  return ec == std::errc{} && ptr == end ? number : 0;
}

bool ModPlugin(const std::wstring& file)
{
  const auto lower = minidump::WideLower(file);
  return lower.size() > 4 && lower.find_first_of(L"\\/:") == lower.npos &&
         (lower.ends_with(L".esp") || lower.ends_with(L".esl") || lower.ends_with(L".esm")) &&
         !crashlogger_core::IsVanillaDlcEspAsciiLower(WideToUtf8(lower));
}

// A spell in a volatile argument register is a clue, not proof that the
// function received that exact argument. Require one unambiguous owner.
std::wstring SpellOwner(const AnalysisResult& r, std::string_view base)
{
  if (r.ambiguous_spell_argument) return {};
  const DumpObject* spell = nullptr;
  for (const auto& object : r.dump_objects) {
    if (!IsArgument(object.location) ||
        (object.type_name != L"SpellItem" && object.type_name != L"RE::SpellItem")) {
      continue;
    }
    if (spell || !object.is_form || !object.form_id || object.source_files.size() != 1 ||
        minidump::WideLower(object.location) == Utf8ToWide(base) ||
        !minidump::IsGameExeModule(object.module)) {
      return {};
    }
    spell = &object;
  }
  std::wstring file = spell ? spell->source_files.front() : L"";
  for (const auto& ref : r.crash_logger_object_refs) {
    if (!IsArgument(ref.best_location)) continue;
    const bool spellType = ref.best_object_type == L"SpellItem*" || ref.best_object_type == L"RE::SpellItem*" ||
                           ref.best_object_type == L"SpellItem" || ref.best_object_type == L"RE::SpellItem";
    if (spell) {
      if (ref.best_location != spell->location) {
        if (spellType) return {};
        continue;
      }
      if (!spellType || !SameFile(ref.esp_name, file) ||
          (!ref.form_id.empty() && FormNumber(ref.form_id) != spell->form_id)) return {};
    } else if (spellType) {
      if (!file.empty() || r.matched_frame_functions.empty() || !FormNumber(ref.form_id) ||
          minidump::WideLower(ref.best_location) == Utf8ToWide(base) ||
          std::ranges::any_of(r.dump_objects, [&](const auto& obj) { return obj.location == ref.best_location; })) return {};
      file = ref.esp_name;
    }
  }
  return ModPlugin(file) ? file : std::wstring{};
}

bool WalkedCandidate(const AnalysisResult& r, const ActionableCandidate& candidate, std::size_t depth)
{
  const auto& file = candidate.module_filename;
  const auto* suspect = FindStackSuspectForModule(r, file);
  return suspect && suspect->first_depth == depth && IsActionableDllCandidate(r, candidate) &&
         !IsGraphicsDriverModule(file) && !minidump::IsExternalSoftwareModule(file, suspect->module_path) &&
         minidump::WideLower(file).ends_with(L".dll") && CandidateHasFamily(candidate, "actionable_stack") &&
         !candidate.has_conflict && !candidate.cross_validated && candidate.conflicting_families.empty() &&
         (candidate.status_id == "related" || candidate.status_id == "reference_clue");
}

bool EventFormRead(const AnalysisResult& r, std::size_t boundary, std::wstring_view top, std::string_view base)
{
  if ((boundary != 2 && boundary != 3) || base != "rcx" ||
      !top.starts_with(L"re::tesform::as<")) {
    return false;
  }
  const auto handler = Function(r, boundary - 1);
  constexpr std::wstring_view method = L"::processevent";
  if (!handler.ends_with(method) || handler.size() <= method.size()) {
    return false;
  }
  if (boundary == 2) {
    return true;
  }
  // Accept a single source check on this sink. A cache refresh or a
  // different class's lookup can fail on the receiver's own state.
  const auto sink = handler.substr(0, handler.size() - method.size());
  const auto helper = Function(r, 1);
  return helper == sink + L"::checksource" || helper == sink + L"::checksourcetype" ||
         helper == sink + L"::validatesource";
}

bool WeakOuterFrame(const ActionableCandidate& candidate)
{
  if (candidate.has_conflict || candidate.cross_validated || !candidate.conflicting_families.empty() ||
      candidate.confidence_level != i18n::ConfidenceLevel::kLow || !CandidateHasFamily(candidate, "actionable_stack")) return false;
  if (candidate.status_id != "reference_clue" &&
      !(candidate.status_id == "related" && CandidateHasFamily(candidate, "history_repeat"))) return false;
  return std::ranges::all_of(candidate.supporting_families, [](const auto& family) {
    return family == "actionable_stack" || family == "crash_logger_frame" || family == "history_repeat";
  });
}

bool CompetingCandidate(const AnalysisResult& r, const ActionableCandidate& other,
                        std::wstring_view plugin, std::size_t boundary)
{
  if (other.has_conflict || other.cross_validated || !other.conflicting_families.empty()) {
    return true;
  }
  // A plugin and its DLL need not have the same MO2 display name.
  if (other.module_filename.empty() && SameFile(other.plugin_name, plugin) &&
      CandidateHasFamily(other, "crash_logger_object_ref")) {
    return false;
  }
  const auto* outer = FindStackSuspectForModule(r, other.module_filename);
  return !WeakOuterFrame(other) || !outer || !outer->first_depth || *outer->first_depth <= boundary + 1;
}

// Some logs retain the frames and filenames but omit the object's ESP.
// Only consider a data source when a specific engine mechanism explains
// the fault and the existing leads are weak, distant stack frames.
void CheckGameInput(AnalysisResult& r, i18n::Language lang, EvidenceBuildContext& ctx)
{
  const auto& fault = r.fault_instruction;
  if (r.exc_code != 0xC0000005u || !r.signature_match || r.signature_match->scope != "mechanism" ||
      r.signature_match->confidence_level != i18n::ConfidenceLevel::kHigh ||
      r.matched_frame_functions.size() < 2 || !r.crash_logger_object_refs.empty() ||
      fault.verdict != "null_pointer" || !fault.address_matches || fault.base_value ||
      !fault.index_register.empty() || !minidump::IsGameExeModule(r.stackwalk_primary_modules[1])) return;
  for (const auto& candidate : r.actionable_candidates) {
    const auto* frame = FindStackSuspectForModule(r, candidate.module_filename);
    if (!frame || !frame->first_depth || *frame->first_depth < 6 || !WeakOuterFrame(candidate)) return;
  }
  const auto inRegister = [](const DumpObject& object) {
    return object.location.starts_with(L"R") && object.location.find(L'+') == std::wstring::npos &&
           object.location != L"RSP" && object.location != L"RIP" &&
           minidump::IsGameExeModule(object.module);
  };
  ActionableCandidate source{};
  const auto& mechanism = r.signature_match->id;
  if (mechanism.starts_with("MAGICCASTER_FINISHCAST_NULL_EFFECT_") && fault.access == "read") {
    const DumpObject* spell = nullptr;
    bool caster = false;
    for (const auto& obj : r.dump_objects) {
      if (!inRegister(obj)) continue;
      if (obj.type_name == L"ActorMagicCaster") caster = true;
      if (obj.type_name != L"SpellItem") continue;
      if (spell || !obj.is_form || !obj.form_id || obj.source_files.size() != 1) return;
      spell = &obj;
    }
    if (!spell || !caster) return;
    const auto& file = spell->source_files.front();
    if (!ModPlugin(file)) return;
    for (const auto& ref : r.crash_logger_unattributed_objects) {
      if (ref.best_location == spell->location && !ref.form_id.empty() &&
          FormNumber(ref.form_id) != spell->form_id) return;
    }
    ctx.inputOrigin = InputOrigin::kCastingSpell;
    ctx.spellSource = file;
    source.plugin_name = file;
    source.display_name = file;
    source.supporting_families = { "dump_object" };
    source.explanation = ctx.en ? L"Spell in a register while finishing a cast." : L"시전을 마칠 때 레지스터에 있던 주문의 출처입니다.";
  } else if (mechanism.starts_with("BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_") &&
             fault.access == "write" && r.mo2_providers_source == "crash_time" && !r.bsa_scan.incomplete_folders) {
    const AnalysisResult::RegisterResource* mesh = nullptr;
    for (const auto& row : r.register_resources) {
      if (!minidump::WideLower(row.path).ends_with(L".nif")) continue;
      if ((mesh && (minidump::WideLower(row.path) != minidump::WideLower(mesh->path) || row.providers != mesh->providers)) ||
          row.providers.size() != 1 || row.providers.front().empty() ||
          SameFile(row.providers.front(), L"overwrite")) return;
      mesh = &row;
    }
    // Require the actual mesh in the blackbox and the shape in that same
    // register. Do not invent an ESP filename based on a folder name.
    if (!mesh || !std::ranges::any_of(r.dump_objects, [&](const auto& obj) {
          return inRegister(obj) && obj.type_name == L"BSTriShape" &&
                 std::ranges::any_of(r.register_resources, [&](const auto& row) {
                   return obj.location == Utf8ToWide(row.location) &&
                          minidump::WideLower(row.path) == minidump::WideLower(mesh->path);
                 });
        }) || !std::ranges::any_of(r.resources, [&](const auto& row) {
          return !row.is_conflict && row.providers == mesh->providers &&
                 minidump::WideLower(row.path) == minidump::WideLower(mesh->path);
        })) return;
    ctx.inputOrigin = InputOrigin::kEffectMesh;
    ctx.effectMesh = mesh->path;
    source.mod_name = mesh->providers.front();
    source.display_name = source.mod_name;
    source.supporting_families = { "resource_provider" };
    source.explanation = ctx.en ? L"At analysis time this mod provides the mesh seen in the register and file trace."
                                : L"분석 시점에 이 모드가 레지스터와 파일 기록에 남은 메시를 제공합니다.";
  } else {
    return;
  }
  source.primary_identifier = source.display_name;
  source.status_id = "reference_clue";
  source.family_count = 1;
  source.confidence_level = i18n::ConfidenceLevel::kLow;
  source.confidence = i18n::ConfidenceText(lang, source.confidence_level);
  r.actionable_candidates.insert(r.actionable_candidates.begin(), std::move(source));
}

// "?$NativeFunction@$$A6AX..." -> "const RE::NativeFunction<void __cdecl(...),void>::`vftable'".
// DumpObject::type_name is the RTTI name without ".?AV" and the final "@@".
// The symbol of the class's virtual table spells the same name in full.
std::wstring UndecorateClassName(std::wstring_view name)
{
  std::array<char, 1024> text{};
  const auto decorated = "??_7" + WideToUtf8(name) + "@@6B@";
  const auto length = UnDecorateSymbolName(decorated.c_str(), text.data(), static_cast<DWORD>(text.size()), UNDNAME_COMPLETE);
  return Utf8ToWide(std::string_view(text.data(), length));
}

// The types a script passes to "NativeFunction<R (Self, Args...), ...>" or to
// SKSE64's "NativeFunction2<Self,R,Args...>". nullopt when the name is cut.
std::optional<std::vector<std::wstring>> ScriptArgumentTypes(std::wstring_view type)
{
  const auto list = type.find(L'<', type.find(L"NativeFunction"));
  if (list == type.npos) return std::nullopt;
  const bool numbered = type[list - 1] >= L'0' && type[list - 1] <= L'9';
  const auto open = numbered ? list : type.find(L'(', list);
  if (open == type.npos) return std::nullopt;
  std::vector<std::wstring> items(1);
  int depth = 0;
  for (const auto c : type.substr(open + 1)) {
    if (!depth && c == (numbered ? L'>' : L')')) {
      // Self is the object the function is called on, or StaticFunctionTag.
      // The VM does not call a function on None, so it is not an argument. A
      // long signature has the VM and the stack ID in front of it.
      std::size_t skip = numbered ? 2 : 1;
      if (items.front().find(L"VirtualMachine") != std::wstring::npos) skip += 2;
      if (items.size() < skip) return std::nullopt;
      items.erase(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(skip));
      return items;
    }
    if (!depth && c == L',') {
      items.emplace_back();
      continue;
    }
    if (c == L'<' || c == L'(') ++depth;
    if (c == L'>' || c == L')') --depth;
    items.back() += c;
  }
  return std::nullopt;
}

// "class RE::TESObjectARMO * __ptr64" -> "TESObjectARMO".
std::wstring PlainTypeName(std::wstring type)
{
  for (const std::wstring_view part : { L"class ", L"struct ", L"enum ", L"RE::", L"__ptr64", L"const", L"*", L"&" }) {
    for (auto at = type.find(part); at != type.npos; at = type.find(part, at)) type.erase(at, part.size());
  }
  const auto first = type.find_first_not_of(L' ');
  return first == type.npos ? std::wstring{} : type.substr(first, type.find_last_not_of(L' ') - first + 1);
}

// The DLL's own function. Inlining can leave a library helper in its place.
std::wstring OwnFunctionName(std::wstring_view symbol)
{
  const auto name = symbol.substr(0, symbol.find(L"+0x"));
  if (name.size() > 80 || name.find_first_of(L"<>()`?@ ") != name.npos) return {};
  for (const std::wstring_view library : { L"RE::", L"REL::", L"SKSE::", L"std::", L"fmt::", L"spdlog::" }) {
    if (name.starts_with(library)) return {};
  }
  return std::wstring(name);
}

std::wstring ArgumentText(const std::optional<std::vector<std::wstring>>& types)
{
  if (!types) return {};
  std::vector<std::wstring> names(types->size());
  std::ranges::transform(*types, names.begin(), PlainTypeName);
  return JoinList(names, names.size(), L", ");
}

// "void __cdecl(StaticFunctionTag, Actor)" in one spelling for the class name
// of an object and for a symbol. Empty without a function type.
std::wstring FunctionType(std::wstring_view type)
{
  const auto list = type.find(L'<', type.find(L"NativeFunction"));
  const auto open = list == type.npos ? type.npos : type.find(L'(', list);
  if (open == type.npos) return {};
  auto end = open;
  for (int depth = 0; end < type.size(); ++end) {
    if (type[end] == L'(') ++depth;
    if (type[end] == L')' && !--depth) break;
  }
  // The base class has a flag in front: "0,void __cdecl(...)".
  const auto start = type.find_first_not_of(L"01,", list + 1);
  auto text = PlainTypeName(std::wstring(type.substr(start, end - start)));
  std::erase(text, L' ');
  return text;
}

}  // namespace

std::wstring PapyrusFunctionName(const PapyrusNativeCall& call)
{
  if (!call.name.empty()) return call.name;
  const auto scope = call.function.rfind(L"::");
  return scope == call.function.npos ? call.function : call.function.substr(scope + 2);
}

std::optional<PapyrusNativeCall> FindPapyrusNativeCall(const AnalysisResult& r)
{
  const auto& fault = r.fault_instruction;
  if (r.exc_code != 0xC0000005u || fault.verdict != "null_pointer" || !fault.address_matches ||
      fault.base_register.empty() || fault.base_value || !fault.index_register.empty()) {
    return std::nullopt;
  }
  const auto& modules = r.stackwalk_primary_modules;
  const auto& frames = r.ShownCallstackFrames();
  std::size_t engine = 1;
  while (engine < modules.size() && SameFile(modules[engine], modules.front())) {
    ++engine;
  }
  // The game runs every native function through this one. Its name comes from
  // the game's address table, so the DLL's symbols are not needed.
  if (engine >= modules.size() || engine >= frames.size() || !minidump::IsGameExeModule(modules[engine]) ||
      frames[engine].find(L"(BSScript::NF_util::NativeFunctionBase::Call+0x") == std::wstring::npos) {
    return std::nullopt;
  }
  // A DLL that hooks the engine function runs in the same place. Require the
  // function object the DLL registered, or that object's method by name. Any
  // other name proves nothing: without a PDB it is the nearest export.
  const auto method = DumpSymbol(r, engine - 1);
  const auto methodName = method.find(L"::MarshallAndDispatch+0x");
  const bool named = method.find(L"NativeFunction") != method.npos && methodName != method.npos;
  // The method's own name tells which function was running. An object on the
  // stack can also be left by an earlier call, so with the name only one of
  // the same function type counts.
  std::vector<std::wstring> types;
  if (named) {
    types.emplace_back(method.substr(0, methodName));
  }
  const auto running = named ? FunctionType(types.front()) : std::wstring{};
  std::vector<std::wstring> registered;
  for (const auto& object : r.dump_objects) {
    if (!object.type_name.starts_with(L"?$NativeFunction") || !SameFile(object.module, modules.front())) {
      continue;
    }
    auto type = UndecorateClassName(object.type_name);
    if (named && FunctionType(type) != running) {
      continue;
    }
    if (std::ranges::find(registered, object.name) == registered.end()) {
      registered.push_back(object.name);
    }
    if (!named && std::ranges::find(types, type) == types.end()) {
      types.push_back(std::move(type));
    }
  }
  if (types.empty()) {
    return std::nullopt;
  }
  PapyrusNativeCall call{};
  call.symbolized = named;
  for (const auto& type : types) {
    const auto arguments = ScriptArgumentTypes(type);
    if (!arguments) {
      continue;
    }
    if (std::ranges::none_of(*arguments, [](const std::wstring& item) {
          return item.find(L'*') != item.npos || item.find(L"BSScript::") != item.npos;
        })) {
      return std::nullopt;
    }
    if (types.size() == 1) {
      call.arguments = ArgumentText(arguments);
    }
  }
  // Two names do not tell which function was running.
  if (registered.size() == 1) {
    if (const auto dot = registered.front().find(L'.'); dot != std::wstring::npos) {
      call.script = registered.front().substr(0, dot);
      call.name = registered.front().substr(dot + 1);
    }
  }
  if (named && engine >= 2) {
    call.function = OwnFunctionName(DumpSymbol(r, engine - 2));
  }
  return call;
}

void PrioritizeInputOrigin(AnalysisResult& r, i18n::Language lang, EvidenceBuildContext& ctx)
{
  const auto& fault = r.fault_instruction;
  const auto& modules = r.stackwalk_primary_modules;
  if (!ctx.isCrashLike || ctx.isHangLike || ctx.isManualCapture || ctx.isFilteredCleanExit ||
      ctx.isForcedClose || ctx.isDamagedSaveSuspected || ctx.gpuDriverErrorSecBeforeCrash ||
      ctx.isSystem || ctx.isHookFramework || r.hook_stub_race.detected ||
      r.earlier_exception.detected || r.second_fault_lead || r.is_second_fault_capture ||
      r.crash_logger_pairing_ambiguous || r.crash_logger_later_crash || r.crash_logger_conflicting_reports ||
      r.crash_logger_process_mismatch || r.crash_logger_location_mismatch || r.crash_logger_is_thread_dump ||
      r.early_frame_conflict ||
      (r.crash_logger_exception_tid && r.crash_logger_exception_tid != r.exc_tid) ||
      (!r.crash_logger_direct_fault_module.empty() && !SameFile(r.crash_logger_direct_fault_module, r.fault_module_filename)) ||
      (r.signature_match && r.signature_match->scope == "root_cause") ||
      !r.suspects_from_stackwalk || !r.exc_tid ||
      r.stackwalk_primary_tid != r.exc_tid || modules.size() < 3 ||
      !SameFile(modules.front(), r.fault_module_filename)) {
    r.script_callers = {};  // searched before these checks were possible
    return;
  }
  if (ctx.isGameExe) {
    CheckGameInput(r, lang, ctx);
    return;
  }
  ctx.papyrusCall = FindPapyrusNativeCall(r);
  if (r.actionable_candidates.size() < 2) return;

  auto& site = r.actionable_candidates.front();
  if (!SameFile(site.module_filename, modules.front()) || !WalkedCandidate(r, site, 0)) {
    return;
  }
  std::size_t next = 1;
  while (next < modules.size() && SameFile(modules[next], modules.front())) {
    ++next;
  }
  if (next > policy::kMaxActionableFrameDepth || next >= modules.size()) {
    return;
  }
  // A module boundary can be reported without assigning responsibility.
  if (const auto* caller = FindActionableCandidateForModule(r, modules[next]);
      caller && WalkedCandidate(r, *caller, next) && !SameFile(site.mod_name, caller->mod_name)) {
    ctx.directCaller = caller->module_filename;
  }
  // History saves both participants. A recent resource or a repeat does
  // not independently establish which one was responsible for the input.
  const bool decoded = fault.verdict == "null_pointer" && fault.access == "read" && fault.address_matches &&
      fault.address < 0x10000 && !fault.base_register.empty() && !fault.base_value && fault.index_register.empty();
  const auto& base = decoded ? fault.base_register : r.matched_null_base;
  if (r.exc_code != 0xC0000005u || base.empty() ||
      (!decoded && !fault.verdict.empty()) ||
      (!r.matched_null_base.empty() && r.matched_null_base != base) ||
      (r.signature_match && r.signature_match->id != "ACCESS_VIOLATION_NULL") ||
      std::ranges::any_of(site.supporting_families, [](const auto& family) {
        return family != "actionable_stack" && family != "crash_logger_frame" &&
               family != "history_repeat" && family != "resource_provider";
      })) {
    return;
  }
  const auto top = Function(r, 0);
  const bool event = EventFormRead(r, next, top, base);
  std::wstring plugin;
  if (!event) {
    if (!top.ends_with(L"::requestcastimpl") && !top.ends_with(L"::castspell") &&
        !top.ends_with(L"::requestcast")) {
      return;
    }
    plugin = SpellOwner(r, base);
    if (plugin.empty()) {
      return;
    }
    // Only a matching data owner may be traced across engine or shared
    // hook frames. Never call that owner the direct caller.
    while (next < modules.size() &&
           (minidump::IsGameExeModule(modules[next]) || minidump::IsKnownHookFramework(modules[next]))) {
      ++next;
    }
  }
  if (next > policy::kMaxActionableFrameDepth || next + 1 >= modules.size() ||
      (!r.matched_frame_functions.empty() && r.matched_frame_functions.size() <= next + 1) ||
      !SameFile(modules[next], modules[next + 1])) {
    return;
  }
  auto& candidates = r.actionable_candidates;
  const auto found = std::find_if(candidates.begin() + 1, candidates.end(), [&](const auto& candidate) {
    return SameFile(candidate.module_filename, modules[next]);
  });
  if (found == candidates.end() || !WalkedCandidate(r, *found, next) ||
      SameFile(site.mod_name, found->mod_name) || SameFile(site.module_filename, found->module_filename)) {
    return;
  }
  auto& origin = *found;
  if (!event && (!SameFile(plugin.substr(0, plugin.size() - 4) + L".dll", origin.module_filename) ||
                 (!origin.plugin_name.empty() && !SameFile(origin.plugin_name, plugin)))) {
    return;
  }
  for (const auto& other : candidates) {
    if (&other != &site && &other != &origin && CompetingCandidate(r, other, plugin, next)) {
      return;
    }
  }

  ctx.inputOrigin = event ? InputOrigin::kEventCaller : InputOrigin::kSpellSource;
  ctx.spellSource = std::move(plugin);
  // Change the order of checks, preserving the raw scores and stack order.
  // Neither the caller nor the receiver is proven to be at fault.
  for (auto* candidate : { &site, &origin }) {
    candidate->confidence_level = i18n::ConfidenceLevel::kLow;
    candidate->confidence = i18n::ConfidenceText(lang, candidate->confidence_level);
  }
  site.explanation = ctx.en ? L"The null read occurred here." : L"이 파일에서 널 포인터를 읽다가 오류가 났습니다.";
  origin.explanation = event
    ? (ctx.en ? L"Called the event handler in " + site.module_filename
              : site.module_filename + L"의 이벤트 처리 함수를 호출했습니다.")
    : (ctx.en ? L"On the call path and shares its name with the spell source " + ctx.spellSource
              : L"호출 경로에 있으며 주문 출처인 " + ctx.spellSource + L"와 파일명이 일치합니다.");
  std::rotate(candidates.begin(), found, found + 1);
}

}  // namespace skydiag::dump_tool::internal
