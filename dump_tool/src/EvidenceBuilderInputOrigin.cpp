#include "EvidenceBuilderPrivate.h"

#include "AnalyzerScoringPolicy.h"
#include "CrashLoggerParseCore.h"
#include "MainThreadWait.h"
#include "MinidumpUtil.h"

namespace skydiag::dump_tool::internal {
namespace {

// Use the walked modules for adjacency. Symbols only refine the meaning of
// an aligned frame. Do not search arbitrary text, source paths or stack scans.
std::wstring Function(const AnalysisResult& r, std::size_t depth)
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
  const auto symbol = frame.substr(bang + 1);
  return minidump::WideLower(symbol.substr(0, symbol.find_first_of(L"+ [(")));
}

// A spell in a volatile argument register is a clue, not proof that the
// function received that exact argument. Require one unambiguous owner.
std::wstring SpellOwner(const AnalysisResult& r)
{
  const DumpObject* spell = nullptr;
  for (const auto& object : r.dump_objects) {
    if ((object.location != L"RCX" && object.location != L"RDX" &&
         object.location != L"R8" && object.location != L"R9") ||
        (object.type_name != L"SpellItem" && object.type_name != L"RE::SpellItem")) {
      continue;
    }
    if (spell || !object.is_form || !object.form_id || object.source_files.size() != 1 ||
        minidump::WideLower(object.location) == Utf8ToWide(r.fault_instruction.base_register) ||
        !minidump::IsGameExeModule(object.module)) {
      return {};
    }
    spell = &object;
  }
  if (!spell) {
    return {};
  }
  const auto& file = spell->source_files.front();
  const auto lower = minidump::WideLower(file);
  if (lower.size() <= 4 || lower.find_first_of(L"\\/") != std::wstring::npos ||
      !(lower.ends_with(L".esp") || lower.ends_with(L".esl") || lower.ends_with(L".esm")) ||
      crashlogger_core::IsVanillaDlcEspAsciiLower(WideToUtf8(lower))) {
    return {};
  }
  for (const auto& ref : r.crash_logger_object_refs) {
    if (SameFile(ref.best_location, spell->location) && !ref.esp_name.empty() && !SameFile(ref.esp_name, file)) {
      return {};
    }
  }
  return file;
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

bool EventFormRead(const AnalysisResult& r, std::size_t boundary, std::wstring_view top)
{
  if ((boundary != 2 && boundary != 3) || r.fault_instruction.base_register != "rcx" ||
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
  return other.status_id != "reference_clue" || !outer || !outer->first_depth ||
         *outer->first_depth <= boundary + 1 || !CandidateHasFamily(other, "actionable_stack") ||
         CandidateHasFamily(other, "crash_logger_object_ref") || CandidateHasFamily(other, "first_chance_context");
}

}  // namespace

void PrioritizeInputOrigin(AnalysisResult& r, i18n::Language lang, EvidenceBuildContext& ctx)
{
  const auto& fault = r.fault_instruction;
  const auto& modules = r.stackwalk_primary_modules;
  if (!ctx.isCrashLike || ctx.isHangLike || ctx.isManualCapture || ctx.isFilteredCleanExit ||
      ctx.isForcedClose || ctx.isDamagedSaveSuspected || ctx.gpuDriverErrorSecBeforeCrash ||
      ctx.isSystem || ctx.isGameExe || ctx.isHookFramework || r.hook_stub_race.detected ||
      r.earlier_exception.detected || r.second_fault_lead || r.is_second_fault_capture ||
      r.crash_logger_pairing_ambiguous || r.crash_logger_later_crash ||
      (!r.crash_logger_direct_fault_module.empty() && !SameFile(r.crash_logger_direct_fault_module, r.fault_module_filename)) ||
      (r.signature_match && r.signature_match->scope == "root_cause") ||
      !r.suspects_from_stackwalk || !r.exc_tid ||
      r.stackwalk_primary_tid != r.exc_tid || modules.size() < 3 ||
      !SameFile(modules.front(), r.fault_module_filename) || r.actionable_candidates.size() < 2) {
    return;
  }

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
  if (r.exc_code != 0xC0000005u ||
      (r.signature_match && r.signature_match->id != "ACCESS_VIOLATION_NULL") ||
      fault.verdict != "null_pointer" || fault.access != "read" || !fault.address_matches ||
      fault.address >= 0x10000 || fault.base_register.empty() || fault.base_value || !fault.index_register.empty() ||
      std::ranges::any_of(site.supporting_families, [](const auto& family) {
        return family != "actionable_stack" && family != "crash_logger_frame" &&
               family != "history_repeat" && family != "resource_provider";
      })) {
    return;
  }
  const auto top = Function(r, 0);
  const bool event = EventFormRead(r, next, top);
  std::wstring plugin;
  if (!event) {
    if (!top.ends_with(L"::requestcastimpl") && !top.ends_with(L"::castspell") &&
        !top.ends_with(L"::requestcast")) {
      return;
    }
    plugin = SpellOwner(r);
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
