// The quick answer (QuickAnswer.h): a Nexus user found the report "too
// complicated ... we are just playing games" (2026-10-21). Players get what
// happened, the suspect, one thing to try and why it is not certain, in plain
// words, before any technical detail; the analysis itself is unchanged.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "AnalyzerInternals.h"
#include "EvidenceBuilder.h"
#include "EvidenceBuilderPrivate.h"
#include "GpuDriverLog.h"
#include "SkyrimDiagCloseRequest.h"
#include "LoadedSaves.h"
#include "ModNames.h"
#include "NextAction.h"
#include "OutputWriterPipeline.h"
#include "SignatureDatabase.h"
#include "SkyrimDiagSaveLoad.h"
#include "SkyrimDiagShared.h"
#include "TroubleshootingGuide.h"
#include "Utf.h"

namespace {

using skydiag::dump_tool::ActionableCandidate;
using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::BuildEvidenceAndSummary;
using skydiag::dump_tool::QuickAnswer;
using skydiag::dump_tool::SuspectItem;
using skydiag::dump_tool::WideToUtf8;
using skydiag::dump_tool::internal::BuildQuickAnswer;
using skydiag::dump_tool::internal::EvidenceBuildContext;
namespace i18n = skydiag::dump_tool::i18n;

constexpr i18n::Language kLanguages[] = { i18n::Language::kEnglish, i18n::Language::kKorean };

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool Contains(std::wstring_view text, std::wstring_view part)
{
  return text.find(part) != std::wstring_view::npos;
}

void RequireNoDisableInstructions(std::wstring_view action)
{
  for (const std::wstring_view instruction :
       { L"끄거나 업데이트", L"Disable or update", L"하나씩 꺼 보며", L"disable them one at a time",
         L"끄는 것은 시험할 때만", L"disable it only to test" }) {
    Require(!Contains(action, instruction), "the action must avoid the old disable instructions");
  }
}

// Words a player should not meet in the first lines. A file name in
// parentheses is fine ("(SmoothCam.dll)"), so "DLL" is matched upper case.
void RequirePlainWords(const QuickAnswer& qa, const char* what)
{
  for (const std::wstring_view field : { std::wstring_view(qa.headline), std::wstring_view(qa.action) }) {
    for (const std::wstring_view jargon :
         { L"DLL", L"stack", L"Stack", L"스택", L"WCT", L"heartbeat", L"signal", L"신호", L"Confidence", L"신뢰도" }) {
      if (Contains(field, jargon)) {
        std::fprintf(stderr, "jargon \"%s\" in: %s\n", WideToUtf8(std::wstring(jargon)).c_str(),
          WideToUtf8(std::wstring(field)).c_str());
        Require(false, what);
      }
    }
  }
  Require(!qa.headline.empty() && !qa.action.empty(), what);
}

EvidenceBuildContext CrashContext(bool en, std::wstring_view faultModule)
{
  EvidenceBuildContext ctx{};
  ctx.en = en;
  ctx.hasException = true;
  ctx.isCrashLike = true;
  ctx.hasModule = !faultModule.empty();
  return ctx;
}

EvidenceBuildContext FreezeContext(bool en)
{
  EvidenceBuildContext ctx{};
  ctx.en = en;
  ctx.isHangLike = true;
  return ctx;
}

AnalysisResult CrashIn(std::wstring module, std::wstring modName)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261021_053954_072.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = std::move(module);
  r.fault_module_path = L"G:\\MO2\\mods\\" + modName + L"\\SKSE\\Plugins\\" + r.fault_module_filename;
  r.fault_module_plus_offset = r.fault_module_filename + L"+0x1de5";
  r.inferred_mod_name = std::move(modName);
  return r;
}

ActionableCandidate Candidate(
  std::string status,
  i18n::ConfidenceLevel level,
  std::wstring module,
  std::wstring modName,
  std::vector<std::string> families)
{
  ActionableCandidate c{};
  c.status_id = std::move(status);
  c.confidence_level = level;
  c.confidence = i18n::ConfidenceText(i18n::Language::kEnglish, level);
  c.module_filename = module;
  c.display_name = std::move(module);
  c.primary_identifier = c.display_name;
  c.mod_name = std::move(modName);
  c.supporting_families = std::move(families);
  c.family_count = static_cast<std::uint32_t>(c.supporting_families.size());
  c.cross_validated = c.status_id == "cross_validated";
  return c;
}

AnalysisResult InputCrash(bool event)
{
  auto r = CrashIn(L"Receiver.dll", L"Effect Handler");
  r.exc_tid = r.stackwalk_primary_tid = 17;
  r.suspects_from_stackwalk = true;
  r.fault_instruction.verdict = "null_pointer";
  r.fault_instruction.access = "read";
  r.fault_instruction.address_matches = true;
  r.fault_instruction.address = r.fault_instruction.effective_address = 24;
  r.fault_instruction.base_register = event ? "rcx" : "rax";
  r.stackwalk_primary_modules = { L"Receiver.dll", event ? L"Receiver.dll" : L"SkyrimSE.exe",
                                  L"Origin.dll", L"Origin.dll" };
  r.stackwalk_primary_frames = {
    event ? L"Receiver.dll!RE::TESForm::As<RE::TESAmmo,void>+0x4" : L"Receiver.dll!CastHook::RequestCast+0x10",
    event ? L"Receiver.dll!DamageSink::ProcessEvent+0x2b" : L"SkyrimSE.exe+0x200",
    L"Origin.dll+0x31", L"Origin.dll+0x55"
  };
  for (const bool receiver : { true, false }) {
    SuspectItem item{};
    item.module_filename = receiver ? L"Receiver.dll" : L"Origin.dll";
    item.inferred_mod_name = receiver ? L"Effect Handler" : L"Example Skills";
    item.first_depth = receiver ? 0u : 2u;
    item.score = receiver ? 16 : 8;
    item.confidence_level = receiver ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
    r.suspects.push_back(item);
  }
  if (!event) {
    auto& spell = r.dump_objects.emplace_back();
    spell.type_name = L"SpellItem";
    spell.module = L"SkyrimSE.exe";
    spell.is_form = true;
    spell.form_id = 0x07000123;
    spell.form_type = 22;
    spell.location = L"RDX";
    spell.source_files = { L"ORIGIN.esl" };
  }
  return r;
}

void TestInputOrigin()
{
  for (const auto lang : kLanguages) {
    for (const bool event : { true, false }) {
      auto r = InputCrash(event);
      BuildEvidenceAndSummary(r, lang);
      const auto& qa = r.quick_answer;
      Require(qa.case_id == (event ? "event_caller" : "spell_source"), "distinguish caller and spell provider");
      Require(qa.suspect_file == L"Origin.dll" && qa.likelihood == "low" && !qa.why_not_certain.empty(),
              "input origin is a tentative first check");
      Require(Contains(qa.context_note, L"Receiver.dll") && Contains(qa.context_note, L"Origin.dll") &&
              Contains(r.summary_sentence, qa.context_note), "preserve both roles in the summary");
      Require(event || Contains(qa.action, L"ORIGIN.esl"), "identify the actual spell file");
      Require(r.actionable_candidates.size() == 2 && r.actionable_candidates.front().module_filename == qa.suspect_file &&
              r.actionable_candidates.back().module_filename == r.fault_module_filename &&
              r.actionable_candidates.front().score < r.actionable_candidates.back().score &&
              r.suspects.front().module_filename == r.fault_module_filename, "keep raw stack and evidence weights intact");
      Require(std::ranges::any_of(r.recommendations, [&](const auto& line) { return Contains(line, qa.action); }) &&
              std::ranges::any_of(r.evidence, [&](const auto& item) { return Contains(item.details, qa.context_note); }),
              "checklist and evidence must agree with the answer");
      RequirePlainWords(qa, "plain input origin answer");
      RequireNoDisableInstructions(qa.action);
    }
  }

  const auto via = [](std::wstring method) {
    auto r = InputCrash(true);
    r.stackwalk_primary_frames.insert(r.stackwalk_primary_frames.begin() + 1, L"Receiver.dll!" + method + L"+0x20");
    r.stackwalk_primary_modules.insert(r.stackwalk_primary_modules.begin() + 1, L"Receiver.dll");
    r.suspects[1].first_depth = 3;
    return r;
  };
  const auto checkRole = [](AnalysisResult r, const char* expected, const char* message) {
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    if (r.quick_answer.case_id != expected) {
      std::fprintf(stderr, "%s: got %s, %zu candidates\n", message, r.quick_answer.case_id.c_str(),
                   r.actionable_candidates.size());
      return false;
    }
    return true;
  };
  bool valid = true;
  auto repeated = via(L"DamageSink::CheckSourceType");
  repeated.bucket_candidate_repeats = { { "effect-handler", 1 }, { "example-skills", 1 } };
  valid &= checkRole(repeated, "event_caller", "history records both participants in a repeated event");
  valid &= checkRole(via(L"Cache::Refresh"), "candidate", "the receiver accessed its own cache");
  valid &= checkRole(via(L"DamageSink::UpdateState"), "candidate", "an internal helper need not read the event");
  auto outer = InputCrash(true);
  SuspectItem bystander{};
  bystander.module_filename = L"Outer.dll";
  bystander.first_depth = 9;
  bystander.confidence_level = i18n::ConfidenceLevel::kLow;
  bystander.score = 1;
  outer.stackwalk_primary_modules.resize(9, L"SkyrimSE.exe");
  outer.stackwalk_primary_modules.push_back(bystander.module_filename);
  outer.suspects.push_back(bystander);
  valid &= checkRole(outer, "event_caller", "a weak outer frame is not a competing caller");
  outer.bucket_candidate_repeats = { { "outer", 1 } };
  valid &= checkRole(outer, "event_caller", "a previous weak outer frame is still only context");
  auto spaced = InputCrash(true);
  spaced.matched_frame_functions = { L"re::tesform::as<class re::tesammo, void>", L"", L"", L"" };
  valid &= checkRole(spaced, "event_caller", "demangler spacing does not change a type");
  auto paired = InputCrash(false);
  paired.crash_logger_direct_fault_module = paired.fault_module_filename;
  paired.crash_logger_direct_fault_eligible = true;
  auto& ref = paired.crash_logger_object_refs.emplace_back();
  ref.esp_name = L"ORIGIN.esl";
  ref.best_object_type = L"SpellItem*";
  ref.best_location = L"RDX";
  ref.relevance_score = 13;
  valid &= checkRole(paired, "spell_source", "the same spell file can have a separate MO2 name");
  ref.best_object_type = L"RE::SpellItem";
  valid &= checkRole(paired, "spell_source", "older logs omit the pointer suffix");
  paired.matched_frame_functions = { L"casthook::requestcast", L"", L"", L"" };
  ref.form_id = L"0x07000124";
  valid &= checkRole(paired, "candidate", "same plugin but a different form is a contradiction");
  ref.form_id = L"0x07000123";
  auto partial = paired;
  partial.dump_objects.clear();
  partial.stackwalk_primary_frames[0] = L"Receiver.dll+0x100";
  partial.fault_instruction = {};
  partial.matched_null_base = "rax";
  valid &= checkRole(partial, "spell_source", "verified log can recover missing symbols, read and spell");
  partial.ambiguous_spell_argument = true;
  valid &= checkRole(partial, "candidate", "a second spell or a patch prevents a unique source");
  partial.ambiguous_spell_argument = false;
  partial.matched_frame_functions.resize(2);
  valid &= checkRole(partial, "candidate", "prefix must reach the spell source");
  ref.esp_name = L"Other.esl";
  valid &= checkRole(paired, "candidate", "a different spell in the same register is contradictory");
  Require(valid, "input evidence must distinguish competing candidates from corroboration");

  auto linked = InputCrash(true);
  linked.stackwalk_primary_frames[0] = L"Receiver.dll+0x100";
  linked.stackwalk_primary_frames[1] = L"Receiver.dll+0x222";
  linked.matched_frame_functions = { L"re::tesform::as<re::tesammo,void>", L"damagesink::processevent", L"", L"" };
  linked.repeated_modules = { { "origin.dll", true }, { "receiver.dll", false } };
  linked.mo2_providers_source = "analysis_time";
  linked.register_resources = { { "RDX", L"scripts\\Ability.pex", { L"Scripts Patch", L"Original" } } };
  BuildEvidenceAndSummary(linked, i18n::Language::kEnglish);
  Require(linked.quick_answer.case_id == "event_caller" && linked.quick_answer.likelihood == "low" &&
          std::ranges::any_of(linked.evidence, [](const auto& item) {
            return Contains(item.details, L"Ability.pex") && Contains(item.details, L"Scripts Patch") &&
                   Contains(item.details, L"Original") && Contains(item.details, L"current MO2");
          }) && std::ranges::any_of(linked.evidence, [](const auto& item) {
            return Contains(item.details, L"origin.dll") && Contains(item.details, L"receiver.dll") &&
                   Contains(item.details, L"before the change");
          }), "linked evidence remains contextual with no recent blackbox resources");

  auto ordinary = InputCrash(true);
  ordinary.stackwalk_primary_frames[0] = L"Receiver.dll!LocalState::Update+0x10";
  BuildEvidenceAndSummary(ordinary, i18n::Language::kEnglish);
  Require(ordinary.quick_answer.suspect_file == L"Receiver.dll" &&
          Contains(ordinary.quick_answer.context_note, L"Origin.dll") &&
          Contains(ordinary.quick_answer.context_note, L"Receiver.dll") &&
          Contains(ordinary.summary_sentence, ordinary.quick_answer.context_note),
          "describe adjacent callers without presuming they supplied bad data");

  const auto unchanged = [](bool event, auto change) {
    auto r = InputCrash(event);
    change(r);
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    Require(r.quick_answer.case_id != "event_caller" && r.quick_answer.case_id != "spell_source" &&
            (r.actionable_candidates.empty() || r.actionable_candidates.front().module_filename != L"Origin.dll"),
            "weak or conflicting input evidence must not move the caller ahead");
  };
  unchanged(true, [](auto& r) { r.suspects_from_stackwalk = false; });
  unchanged(true, [](auto& r) { r.exc_tid = 99; });
  unchanged(true, [](auto& r) { r.is_second_fault_capture = true; });
  unchanged(true, [](auto& r) { r.earlier_exception.detected = true; });
  unchanged(true, [](auto& r) { r.crash_logger_pairing_ambiguous = true; });
  unchanged(true, [](auto& r) { r.crash_logger_exception_tid = 293; });
  unchanged(true, [](auto& r) { r.early_frame_conflict = true; });
  unchanged(true, [](auto& r) { r.matched_frame_functions = { L"cache::refresh", L"", L"", L"" }; });
  unchanged(true, [](auto& r) { r.matched_null_base = "rax"; });
  unchanged(true, [](auto& r) { r.crash_logger_direct_fault_module = L"Other.dll"; });
  unchanged(true, [](auto& r) { r.fault_instruction.base_value = 4; });
  unchanged(true, [](auto& r) { r.fault_instruction.access = "write"; });
  unchanged(true, [](auto& r) { r.fault_instruction.address_matches = false; });
  unchanged(true, [](auto& r) { r.stackwalk_primary_modules.pop_back(); });
  unchanged(true, [](auto& r) { r.suspects[1].first_depth.reset(); });
  unchanged(true, [](auto& r) { r.stackwalk_primary_frames[0] = L"Receiver.dll!Cache::Lookup+0x1"; });
  unchanged(true, [](auto& r) { r.stackwalk_primary_frames[1] = L"Receiver.dll+0x20 [Sink::ProcessEvent.cpp:4]"; });
  unchanged(true, [](auto& r) { r.stackwalk_primary_frames[1] = L"Other.dll!Sink::ProcessEvent+0x1"; });
  unchanged(true, [](auto& r) { r.stackwalk_primary_modules[2] = L"SkyrimSE.exe"; });
  unchanged(false, [](auto& r) { r.dump_objects.clear(); });
  unchanged(false, [](auto& r) { r.dump_objects[0].location = L"RSP+20"; });
  unchanged(false, [](auto& r) { r.fault_instruction.base_register = "rdx"; });
  unchanged(false, [](auto& r) { r.dump_objects[0].source_files = { L"OriginPatch.esp" }; });
  unchanged(false, [](auto& r) { r.dump_objects[0].source_files.push_back(L"Patch.esp"); });
  unchanged(false, [](auto& r) { r.stackwalk_primary_modules[1] = L"ThirdParty.dll"; });
  unchanged(false, [](auto& r) { r.stackwalk_primary_frames[0] = L"Receiver.dll!Actor::Update+0x2"; });
}

void TestMissingLogOwner()
{
  auto crash = [](bool mesh) {
    auto r = CrashIn(L"SkyrimSE.exe", L"");
    r.exc_tid = r.stackwalk_primary_tid = 12;
    r.stackwalk_primary_modules.resize(8, L"SkyrimSE.exe");
    r.stackwalk_primary_modules.back() = L"Distant.dll";
    r.matched_frame_functions.resize(3);
    r.crash_logger_first_actionable_probable_module = L"Distant.dll";
    r.crash_logger_first_actionable_probable_depth = 7;
    r.crash_logger_first_actionable_probable_eligible = true;
    r.suspects_from_stackwalk = true;
    auto& frame = r.suspects.emplace_back();
    frame.module_filename = L"Distant.dll";
    frame.first_depth = 7;
    frame.confidence_level = i18n::ConfidenceLevel::kLow;
    frame.score = 1;
    auto& sig = r.signature_match.emplace();
    sig.id = mesh ? "BS_PARABOLIC_CULLING_ALPHA_GROUP_OVERFLOW_1_6_1170" : "MAGICCASTER_FINISHCAST_NULL_EFFECT_1_6_1170";
    sig.recommendations.push_back(L"Specific engine advice");
    sig.confidence_level = i18n::ConfidenceLevel::kHigh;
    r.fault_instruction.verdict = "null_pointer";
    r.fault_instruction.address_matches = true;
    r.fault_instruction.access = mesh ? "write" : "read";
    r.fault_instruction.base_register = "rax";
    auto& obj = r.dump_objects.emplace_back();
    obj.module = L"SkyrimSE.exe";
    obj.location = L"RSI";
    if (mesh) {
      obj.type_name = L"BSTriShape";
      r.mo2_providers_source = "crash_time";
      r.register_resources.push_back({ "RSI", L"meshes\\fx\\Arc.nif", { L"Arc effect" } });
      auto& hit = r.resources.emplace_back();
      hit.path = L"meshes\\fx\\arc.nif";
      hit.providers = { L"Arc effect" };
    } else {
      obj.type_name = L"SpellItem";
      obj.is_form = true;
      obj.form_id = 0x02000123;
      obj.source_files = { L"Lightning.esp" };
      auto& caster = r.dump_objects.emplace_back();
      caster.type_name = L"ActorMagicCaster";
      caster.location = L"RDI";
      caster.module = L"SkyrimSE.exe";
    }
    return r;
  };
  for (bool mesh : { true, false }) {
    const auto verify = [mesh](AnalysisResult r, bool expected) {
      BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
      const auto& q = r.quick_answer;
      Require((q.case_id == (mesh ? "effect_mesh" : "casting_spell")) == expected, "require aligned game mechanism and data");
      if (!expected) return;
      Require(std::ranges::find(r.recommendations, L"Specific engine advice") != r.recommendations.end() &&
              std::ranges::none_of(r.recommendations, [](const auto& rec) { return Contains(rec, L"Look at any SKSE plugin DLLs"); }),
              "keep specific engine advice and omit generic outer DLL advice");
      Require(q.likelihood == "low" && !q.why_not_certain.empty() && Contains(r.summary_sentence, q.context_note) &&
              !Contains(r.summary_sentence, L"Distant.dll") &&
              (mesh ? q.suspect_mod == L"Arc effect" && q.suspect_file == L"Arc.nif" : q.suspect_file == L"Lightning.esp") &&
              r.suspects.front().module_filename == L"Distant.dll", "name the data source without inventing an ESP or changing the stack");
    };
    verify(crash(mesh), true);
    auto changed = crash(mesh);
    changed.bucket_candidate_repeats = { { "distant", 1 }, { mesh ? "arc effect" : "lightning", 1 } };
    verify(changed, true);
    changed.matched_frame_functions.clear();
    verify(changed, false);
    changed = crash(mesh);
    changed.suspects.front().first_depth = 1;
    verify(changed, false);
    changed = crash(mesh);
    if (mesh) changed.mo2_providers_source = "analysis_time";
    else changed.dump_objects.pop_back();
    verify(changed, false);
    changed = crash(mesh);
    if (mesh) changed.register_resources.front().providers.push_back(L"Patch");
    else changed.dump_objects.front().source_files.push_back(L"Patch.esp");
    verify(changed, false);
    if (mesh) {
      changed = crash(true);
      auto& file = changed.register_resources.front();
      auto& recent = changed.resources.front();
      file.archive_providers.push_back({ L"Old version", L"Arc.bsa" });
      recent.archive_providers = file.archive_providers;
      verify(changed, true);
      auto removed = changed;
      removed.bsa_scan.incomplete_folders = true;
      verify(removed, false);
      auto repeated = changed;
      repeated.register_resources.push_back({ "RAX", file.path, file.providers });
      verify(repeated, true);
      changed.bsa_scan.skipped = 1;
      file.providers.clear();
      recent.providers.clear();
      verify(changed, false);
      BuildEvidenceAndSummary(changed, i18n::Language::kEnglish);
      Require(std::ranges::any_of(changed.evidence, [](const auto& clue) {
        return Contains(clue.details, L"RSI") && Contains(clue.details, L"Old version (Arc.bsa)") &&
               !Contains(clue.details, L"provider unknown");
      }), "show archive-only register evidence without treating it as a captured provider");
      Require(std::ranges::any_of(changed.evidence, [](const auto& clue) {
        return Contains(clue.details, L"Skipped archives: 1");
      }), "expose incomplete archive scans in report evidence");
    }
  }
}

// A script called a function of Armor.dll and the DLL then used a null
// pointer. The frames and the object's type name follow the real crashes of
// 2026-12-17 and 18. A separate guard script, not the dumps, showed that None
// was passed there.
AnalysisResult ScriptCallCrash()
{
  auto r = CrashIn(L"Armor.dll", L"Armor Variants");
  r.exc_tid = r.stackwalk_primary_tid = 17;
  r.suspects_from_stackwalk = true;
  r.fault_instruction.verdict = "null_pointer";
  r.fault_instruction.access = "read";
  r.fault_instruction.address_matches = true;
  r.fault_instruction.address = r.fault_instruction.effective_address = 0x218;
  r.fault_instruction.base_register = "rdx";
  r.stackwalk_primary_modules = { L"Armor.dll", L"Armor.dll", L"Armor.dll", L"SkyrimSE.exe", L"Engine.dll" };
  r.stackwalk_primary_frames = {
    L"Armor.dll+0x1737f", L"Armor.dll+0x484db", L"Armor.dll+0x1664c",
    L"SkyrimSE.exe+0x143de05 (BSScript::NF_util::NativeFunctionBase::Call+0x205, ID 104651)", L"Engine.dll+0x837cd"
  };
  SuspectItem item{};
  item.module_filename = L"Armor.dll";
  item.inferred_mod_name = L"Armor Variants";
  item.first_depth = 0;
  item.score = 24;
  item.confidence_level = i18n::ConfidenceLevel::kMedium;
  r.suspects.push_back(item);
  return r;
}

void AddNativeFunction(AnalysisResult& r, std::wstring type, std::wstring module = L"Armor.dll")
{
  auto& object = r.dump_objects.emplace_back();
  object.type_name = std::move(type);
  object.module = std::move(module);
  object.location = L"RSP+B0";
}

void TestPapyrusNativeCall()
{
  constexpr const wchar_t* kActorArmor =
    L"?$NativeFunction@$$A6AXPEAUStaticFunctionTag@RE@@PEAVActor@2@PEAVTESObjectARMO@2@@ZX@RE";
  const std::wstring binding =
    L"Armor.dll!RE::BSScript::NativeFunction<0,void __cdecl(RE::StaticFunctionTag *,RE::Actor *,RE::TESObjectARMO *),"
    L"void,RE::StaticFunctionTag *,RE::Actor *,RE::TESObjectARMO *>::MarshallAndDispatch+0xac [NativeFunction.h:99]";

  for (const auto lang : kLanguages) {
    auto plain = ScriptCallCrash();
    BuildEvidenceAndSummary(plain, lang);
    auto r = ScriptCallCrash();
    AddNativeFunction(r, kActorArmor);
    BuildEvidenceAndSummary(r, lang);
    const auto& qa = r.quick_answer;
    Require(plain.quick_answer.case_id == "candidate" && qa.case_id == "papyrus_call", "recognize a crash in a script call");
    Require(qa.suspect_file == L"Armor.dll" && qa.likelihood == plain.quick_answer.likelihood &&
            qa.headline == plain.quick_answer.headline &&
            r.actionable_candidates.size() == plain.actionable_candidates.size() &&
            r.actionable_candidates.front().confidence_level == plain.actionable_candidates.front().confidence_level,
            "the script call explains the crash without changing the suspect or its likelihood");
    Require(Contains(qa.context_note, L"Papyrus") && Contains(qa.context_note, L"Armor.dll") &&
            Contains(r.summary_sentence, qa.context_note), "say that a script called this file");
    Require(Contains(qa.context_note, L"None") && !qa.why_not_certain.empty() && qa.action != plain.quick_answer.action,
            "None is a possibility, and the mods that call this one are worth a check");
    Require(std::ranges::any_of(r.recommendations, [&](const auto& line) { return Contains(line, qa.action); }) &&
            std::ranges::any_of(r.evidence, [](const auto& item) { return Contains(item.details, L"Actor, TESObjectARMO"); }),
            "the checklist repeats the action and the evidence lists the argument types");
    RequirePlainWords(qa, "plain script call answer");
    RequireNoDisableInstructions(qa.action);
  }

  const auto answer = [](AnalysisResult r) {
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    return r;
  };
  const auto with = [&](const wchar_t* type) {
    auto r = ScriptCallCrash();
    AddNativeFunction(r, type);
    return r;
  };
  const auto symbols = [&](std::wstring function) {
    auto r = ScriptCallCrash();
    r.stackwalk_primary_frames[1] = L"Armor.dll!" + function + L"+0x1eb [Manager.cpp:342]";
    r.stackwalk_primary_frames[2] = binding;
    return r;
  };

  // Symbols alone identify the call, and name the function on the path.
  auto named = answer(symbols(L"Manager::ResetVariant"));
  Require(named.quick_answer.case_id == "papyrus_call" && Contains(named.quick_answer.context_note, L"ResetVariant") &&
          std::ranges::any_of(named.evidence, [](const auto& item) {
            return Contains(item.details, L"Manager::ResetVariant") && Contains(item.details, L"Actor, TESObjectARMO");
          }), "name the function when symbols show it");
  for (const auto* library : { L"RE::TESForm::LookupByID", L"std::invoke<void (__cdecl*)(int)>" }) {
    named = answer(symbols(library));
    Require(named.quick_answer.case_id == "papyrus_call" && !Contains(named.quick_answer.context_note, L"LookupByID") &&
            !Contains(named.quick_answer.context_note, L"invoke"), "an inlined library helper is not the called function");
  }

  // Without a PDB every frame shows the DLL's nearest export.
  auto exported = with(kActorArmor);
  for (std::size_t i = 0; i < 3; ++i) exported.stackwalk_primary_frames[i] = L"Armor.dll!SKSEPlugin_Load+0x5a3c0";
  exported = answer(exported);
  Require(exported.quick_answer.case_id == "papyrus_call" && !Contains(exported.quick_answer.context_note, L"SKSEPlugin"),
          "an export name neither hides the call nor names the function");

  // A repeated type is abbreviated in the decorated name; SKSE64's own class
  // has no function type to read the arguments from.
  for (const auto* type : { L"?$NativeFunction@$$A6AXPEAVActor@RE@@0@ZX@RE",
                            L"?$NativeFunction2@UStaticFunctionTag@@XPEAVActor@@PEAVTESObjectARMO@@" }) {
    Require(answer(with(type)).quick_answer.case_id == "papyrus_call", "accept other spellings of the function class");
  }

  const auto unchanged = [&](AnalysisResult r, const char* message) {
    r = answer(std::move(r));
    Require(r.quick_answer.case_id == "candidate" && r.quick_answer.context_note.empty(), message);
  };
  unchanged(with(L"?$NativeFunction@$$A6AHPEAUStaticFunctionTag@RE@@HM_N@ZX@RE"), "numbers cannot be None");
  unchanged(with(L"?$NativeFunction@$$A6AXPEAVActor@RE@@@ZX@RE"), "a script cannot call a function on None");
  auto other = ScriptCallCrash();
  AddNativeFunction(other, kActorArmor, L"Engine.dll");
  unchanged(other, "another file's function object");
  other = with(kActorArmor);
  other.stackwalk_primary_frames[3] = L"SkyrimSE.exe+0x9c09e7 (ID 53926+0xee7)";
  unchanged(other, "called by another engine function");
  other = with(kActorArmor);
  other.stackwalk_primary_modules[2] = L"Engine.dll";
  other.stackwalk_primary_frames[2] = L"Engine.dll+0x10";
  unchanged(other, "another file sits between the engine and the fault");
  other = ScriptCallCrash();
  other.stackwalk_primary_frames[2] = L"Armor.dll!Hooks::NativeCall+0x10";
  unchanged(other, "a hook on the engine function is not a called function");
  other = with(kActorArmor);
  other.fault_instruction.verdict = "bad_pointer";
  other.fault_instruction.base_value = 0x1234567800000000u;
  unchanged(other, "the DLL used a damaged pointer, not an empty one");
  auto longForm = symbols(L"Manager::Count");
  longForm.stackwalk_primary_frames[2] =
    L"Armor.dll!RE::BSScript::NativeFunction<1,void __cdecl(RE::BSScript::Internal::VirtualMachine *,unsigned int,"
    L"RE::StaticFunctionTag *,int),void,RE::StaticFunctionTag *,int>::MarshallAndDispatch+0xac";
  unchanged(longForm, "the VM pointer of a long signature is not a script argument");
  AddNativeFunction(longForm, kActorArmor);
  unchanged(longForm, "the running method outweighs an object left by an earlier call");
  unchanged(with(L"?$NativeFunction0@UStaticFunctionTag@@X"), "SKSE64's class without arguments");
  unchanged(with(L"?$NativeFunction1@UStaticFunctionTag@@XH"), "SKSE64's class with a number");

  // Without symbols, two objects do not tell which function was running.
  auto two = with(kActorArmor);
  AddNativeFunction(two, L"?$NativeFunction@$$A6AXPEAVActor@RE@@0@ZX@RE");
  two = answer(two);
  Require(two.quick_answer.case_id == "papyrus_call" &&
          std::ranges::none_of(two.evidence, [](const auto& item) { return Contains(item.details, L"Actor, TESObjectARMO"); }),
          "both may receive None, but neither signature is certain");
  two = with(kActorArmor);
  AddNativeFunction(two, L"?$NativeFunction@$$A6AHPEAUStaticFunctionTag@RE@@HM_N@ZX@RE");
  unchanged(two, "the function that was running may take only numbers");

  // The registered name is the one scripts use. It replaces the C++ name,
  // unless the object belongs to a call with other arguments.
  auto registered = symbols(L"Manager::DoReset");
  AddNativeFunction(registered, kActorArmor);
  registered.dump_objects.back().name = L"DynamicArmor.ResetVariant";
  Require(Contains(answer(registered).quick_answer.context_note, L"(DynamicArmor.ResetVariant)"), "name the function as scripts do");
  registered.dump_objects.back().type_name = L"?$NativeFunction@$$A6AXPEAUStaticFunctionTag@RE@@PEAVTESForm@2@@ZX@RE";
  const auto stale = answer(registered).quick_answer.context_note;
  Require(Contains(stale, L"DoReset") && !Contains(stale, L"ResetVariant"), "an earlier call does not name this one");
  for (const auto* signature : { L"?$NativeFunction@$$A6AHPEAUStaticFunctionTag@RE@@PEAVActor@2@PEAVTESObjectARMO@2@@ZX@RE",
                                 L"?$NativeFunction@$$A6AXPEAVTESForm@RE@@PEAVActor@2@PEAVTESObjectARMO@2@@ZX@RE" }) {
    registered.dump_objects.back().type_name = signature;
    Require(!Contains(answer(registered).quick_answer.context_note, L"ResetVariant"),
            "another result type or target object is another function");
  }

  // A crash this case leaves out keeps no search result either.
  auto excluded = with(kActorArmor);
  excluded.script_callers.function = L"ResetVariant";
  excluded.script_callers.mods = { { L"Helmet Toggle", { L"HT_Player.pex" } } };
  excluded.is_second_fault_capture = true;
  Require(answer(excluded).script_callers.function.empty(), "no callers for a crash without this answer");

  // Mods found to use the function are the first thing to check.
  for (const auto lang : kLanguages) {
    auto used = with(kActorArmor);
    used.script_callers.function = L"ResetVariant";
    used.script_callers.mods = { { L"Helmet Toggle", { L"HT_Player.pex", L"HT_Follower.pex" } } };
    BuildEvidenceAndSummary(used, lang);
    const auto& qa = used.quick_answer;
    Require(qa.suspect_file == L"Armor.dll" && qa.likelihood == "medium" && used.actionable_candidates.size() == 1,
            "a script that names the function is not a suspect");
    Require(Contains(qa.action, L"Helmet Toggle") && std::ranges::any_of(used.evidence, [](const auto& item) {
              return Contains(item.details, L"Helmet Toggle (HT_Player.pex, HT_Follower.pex)");
            }), "name the mod to check and list its scripts");
    RequirePlainWords(qa, "plain script caller answer");
    RequireNoDisableInstructions(qa.action);
    used.script_callers.mods.resize(5, used.script_callers.mods.front());
    BuildEvidenceAndSummary(used, lang);
    Require(Contains(used.quick_answer.action, L"5") && !Contains(used.quick_answer.action, L"Helmet Toggle"),
            "many mods are counted, not listed, in the advice");
  }

  // Another lead keeps its own answer. The call stays visible as context.
  auto elsewhere = with(kActorArmor);
  auto& owner = elsewhere.crash_logger_object_refs.emplace_back();
  owner.esp_name = L"OtherMod.esp";
  owner.best_object_type = L"Character*";
  owner.best_location = L"RCX";
  owner.relevance_score = 16;
  elsewhere = answer(elsewhere);
  Require(elsewhere.quick_answer.suspect_file == L"OtherMod.esp" && elsewhere.quick_answer.case_id != "papyrus_call" &&
          Contains(elsewhere.quick_answer.context_note, L"Papyrus"), "the script call does not replace another suspect");
  Require(std::ranges::any_of(elsewhere.evidence, [](const auto& item) { return Contains(item.details, L"Actor, TESObjectARMO"); }),
          "the evidence keeps the script call whatever the lead is");
}

void TestCrashWithHighCandidate()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = CrashIn(L"ExampleMod.dll", L"Example Mod");
    r.actionable_candidates.push_back(Candidate(
      "cross_validated", i18n::ConfidenceLevel::kHigh, L"ExampleMod.dll", L"Example Mod",
      { "actionable_stack", "crash_logger_frame", "history_repeat" }));
    const auto qa = BuildQuickAnswer(r, lang, CrashContext(en, r.fault_module_filename));
    Require(qa.kind == "crash" && qa.case_id == "candidate", "a crash with a candidate");
    Require(qa.likelihood == "high", "the candidate's High");
    Require(qa.suspect_mod == L"Example Mod" && qa.suspect_file == L"ExampleMod.dll", "MO2 mod name and file");
    Require(qa.likelihood_text == (en ? L"likely" : L"가능성 높음"), "plain likelihood");
    Require(qa.why_not_certain.empty(), "no doubt line when likely");
    Require(qa.action == (en
      ? L"First check whether Example Mod shows up again if this repeats, and if you added it yourself, verify its "
        L"version and requirements. If it came with a modlist, avoid disabling it blindly and share this report when "
        L"asking for help."
      : L"Example Mod이(가) 같은 상황에서 반복해서 나오는지 먼저 확인하고, 직접 추가한 모드라면 버전·선행 모드를 "
        L"점검하세요. 모드팩 기본 모드라면 임의로 끄지 말고 이 리포트를 공유해 확인해 보세요."),
      "the DLL action advises checking repetition and sharing the report safely");
    RequireNoDisableInstructions(qa.action);
    RequirePlainWords(qa, "high candidate");

    // A crash that keeps coming back can be rated High. The script call must
    // still be mentioned, without a doubt line.
    auto ctx = CrashContext(en, r.fault_module_filename);
    ctx.papyrusCall.emplace();
    const auto called = BuildQuickAnswer(r, lang, ctx);
    Require(called.case_id == "papyrus_call" && called.likelihood == "high" && called.why_not_certain.empty() &&
            Contains(called.context_note, L"None"), "a likely suspect still mentions the script call");
  }
}

void TestCrashWithMediumCandidateElsewhere()
{
  // The 2026-10-21 field crash: reported in ffx_backend_dx11_x64.dll, the
  // candidate is ffx_fsr3upscaler_x64.dll of the same MO2 mod.
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = CrashIn(L"ffx_backend_dx11_x64.dll", L"SkyrimUpscalerAIOBuild22");
    r.actionable_candidates.push_back(Candidate(
      "related", i18n::ConfidenceLevel::kMedium, L"ffx_fsr3upscaler_x64.dll", L"SkyrimUpscalerAIOBuild22",
      { "actionable_stack", "crash_logger_frame" }));
    const auto qa = BuildQuickAnswer(r, lang, CrashContext(en, r.fault_module_filename));
    Require(qa.case_id == "candidate" && qa.likelihood == "medium", "the Medium candidate");
    Require(qa.suspect_mod == L"SkyrimUpscalerAIOBuild22", "the MO2 mod, not a raw path");
    Require(qa.suspect_file == L"ffx_fsr3upscaler_x64.dll", "the candidate's file");
    Require(Contains(qa.headline, L"SkyrimUpscalerAIOBuild22 (ffx_fsr3upscaler_x64.dll)"), "headline names mod and file");
    Require(qa.likelihood_text == (en ? L"possible" : L"가능성 중간"), "plain likelihood");
    Require(Contains(qa.why_not_certain, en ? L"crashed inside this mod" : L"이 모드 안에서 튕겼지만"),
      "the same mod as the fault module");
    RequirePlainWords(qa, "medium candidate");

    // A candidate in another mod than the fault module.
    auto other = CrashIn(L"Victim.dll", L"Victim Mod");
    other.actionable_candidates.push_back(Candidate(
      "related", i18n::ConfidenceLevel::kMedium, L"Culprit.dll", L"Culprit Mod", { "crash_logger_frame" }));
    const auto elsewhere = BuildQuickAnswer(other, lang, CrashContext(en, other.fault_module_filename));
    Require(elsewhere.suspect_mod == L"Culprit Mod", "the candidate, not the fault module");
    Require(Contains(elsewhere.why_not_certain, en ? L"another file" : L"다른 파일"), "crashed elsewhere");
  }
}

void TestCrashWithLowFaultModuleOnly()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = CrashIn(L"ExampleMod.dll", L"Example Mod");
    const auto qa = BuildQuickAnswer(r, lang, CrashContext(en, r.fault_module_filename));
    Require(qa.case_id == "fault_module" && qa.likelihood == "low", "only the fault location");
    Require(qa.likelihood_text == (en ? L"weak" : L"가능성 낮음"), "plain likelihood");
    Require(Contains(qa.why_not_certain, en ? L"another mod can cause a crash that shows up here"
                                           : L"다른 모드가 일으킨 문제가 여기서 드러나는"),
      "the victim-location caveat in plain words");
    RequirePlainWords(qa, "low fault module");
  }
}

void TestCrashWithHookFramework()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto r = CrashIn(L"hdtsmp64.dll", L"Faster HDT-SMP");
    auto ctx = CrashContext(en, r.fault_module_filename);
    ctx.isHookFramework = true;
    const auto qa = BuildQuickAnswer(r, lang, ctx);

    Require(qa.case_id == "hook_framework" && qa.suspect_file == L"hdtsmp64.dll", "the hook framework is the lead");
    Require(qa.action == (en
      ? L"Check whether Faster HDT-SMP repeats, and if you manage your own list, verify its latest version and patches "
        L"(other mods depend on it, so avoid disabling it in a modlist and share this report for help)."
      : L"Faster HDT-SMP이(가) 반복해서 나오는지 확인하고, 직접 관리 중이라면 최신 버전·호환 패치를 점검하세요"
        L"(다른 모드들이 의존하므로 모드팩에서는 임의로 끄지 말고 리포트를 공유해 확인하세요)."),
      "the hook framework action accounts for dependent mods");
    RequireNoDisableInstructions(qa.action);
  }
}

void TestConflictingCandidatesNameBoth()
{
  auto r = CrashIn(L"ExampleMod.dll", L"Example Mod");
  r.actionable_candidates.push_back(
    Candidate("conflicting", i18n::ConfidenceLevel::kMedium, L"First.dll", L"First Mod", { "crash_logger_frame" }));
  r.actionable_candidates.push_back(
    Candidate("conflicting", i18n::ConfidenceLevel::kMedium, L"Second.dll", L"Second Mod", { "actionable_stack" }));
  const auto qa = BuildQuickAnswer(r, i18n::Language::kEnglish, CrashContext(true, r.fault_module_filename));
  Require(qa.suspect_mod == L"First Mod", "the first candidate leads");
  Require(Contains(qa.why_not_certain, L"Second Mod"), "the doubt names the other mod");

  // The viewer compares the same pair, whatever stands between them.
  const auto peerIndex = [](const AnalysisResult& result) {
    const auto json = skydiag::dump_tool::BuildSummaryJson(result, std::filesystem::temp_directory_path(), L"stem", false);
    return json.value("conflict_peer_index", -1);
  };
  auto between = r;
  between.actionable_candidates[0].has_conflict = between.actionable_candidates[1].has_conflict = true;
  between.actionable_candidates.insert(between.actionable_candidates.begin() + 1,
    Candidate("related", i18n::ConfidenceLevel::kMedium, L"Between.dll", L"Between Mod", { "resource_provider" }));
  Require(Contains(BuildQuickAnswer(between, i18n::Language::kEnglish, CrashContext(true, r.fault_module_filename)).why_not_certain,
                   L"Second Mod") && peerIndex(between) == 2, "the summary gives the index of the candidate it compared");
  between.actionable_candidates[0].status_id = "related";
  Require(peerIndex(between) == -1, "no index without a comparison");

  r.fault_module_filename = L"First.dll";
  auto ctx = CrashContext(true, r.fault_module_filename);
  const auto before = BuildQuickAnswer(r, i18n::Language::kEnglish, ctx);
  ctx.papyrusCall.emplace();
  const auto called = BuildQuickAnswer(r, i18n::Language::kEnglish, ctx);
  Require(Contains(called.context_note, L"Papyrus") && Contains(called.why_not_certain, L"Second Mod") &&
          called.action == before.action && called.case_id == before.case_id,
          "a script call must not hide the competing mod");
}

void TestCrashWithNoSuspect()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"ntdll.dll";
    r.fault_module_path = L"C:\\Windows\\System32\\ntdll.dll";
    auto ctx = CrashContext(en, r.fault_module_filename);
    ctx.isSystem = true;
    const auto qa = BuildQuickAnswer(r, lang, ctx);
    Require(qa.case_id == "none" && qa.likelihood == "none", "nothing to name");
    Require(qa.suspect_mod.empty() && qa.likelihood_text.empty() && qa.why_not_certain.empty(), "no suspect fields");
    Require(Contains(qa.headline, en ? L"could not name a mod" : L"원인 모드는 특정하지 못했습니다"), "says so");
    Require(Contains(qa.action, en ? L"Share this report when asking for help" : L"이 리포트를 함께 공유"),
      "share the report");
    RequirePlainWords(qa, "no suspect");
  }
}

void TestSystemCrashFrameClueLeadsQuickAnswerAndSummary()
{
  for (const auto lang : kLanguages) {
    AnalysisResult r{};
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"ntdll.dll";
    r.fault_module_path = L"C:\\Windows\\System32\\ntdll.dll";
    r.crash_logger_first_actionable_probable_eligible = true;
    r.crash_logger_first_actionable_probable_module = L"FrameClue.dll";
    r.crash_logger_first_actionable_probable_depth = 3u;
    r.suspects_from_stackwalk = true;
    SuspectItem stackSuspect{};
    stackSuspect.module_filename = L"StackSuspect.dll";
    stackSuspect.inferred_mod_name = L"Stack Suspect";
    stackSuspect.confidence_level = i18n::ConfidenceLevel::kLow;
    stackSuspect.confidence = i18n::ConfidenceText(lang, stackSuspect.confidence_level);
    r.suspects.push_back(stackSuspect);

    BuildEvidenceAndSummary(r, lang);

    Require(r.actionable_candidates.size() == 2u, "frame and stack produce different candidates");
    const auto& frame = r.actionable_candidates[0];
    const auto& stack = r.actionable_candidates[1];
    Require(frame.module_filename == r.crash_logger_first_actionable_probable_module &&
              frame.status_id == "reference_clue" && frame.score == 4u,
      "the frame-only reference clue ranks first");
    Require(stack.module_filename == stackSuspect.module_filename && stack.score == 3u &&
              stack.confidence_level == i18n::ConfidenceLevel::kLow,
      "the Low stack candidate ranks second");
    // Both follow the top actionable candidate (and the recommendations), as
    // the game-EXE branch does: the frame clue, not the weaker stack suspect.
    Require(Contains(r.summary_sentence, frame.module_filename), "the summary names the frame clue");
    Require(!Contains(r.summary_sentence, stackSuspect.module_filename), "the summary does not lead with the stack suspect");
    Require(r.quick_answer.case_id == "candidate" && r.quick_answer.suspect_file == frame.module_filename,
      "the quick answer names the same frame clue as the summary");
  }
}

void TestExternalSoftware()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"NvTelemetryBridge64.dll";
    r.fault_module_path = L"C:\\Program Files\\NVIDIA Corporation\\NvTelemetry\\NvTelemetryBridge64.dll";
    r.fault_module_external_software = L"NVIDIA";
    auto ctx = CrashContext(en, r.fault_module_filename);
    ctx.isSystem = true;
    ctx.externalSoftware = r.fault_module_external_software;
    const auto qa = BuildQuickAnswer(r, lang, ctx);
    Require(qa.case_id == "external_software" && qa.likelihood == "low", "a program outside the mods");
    Require(qa.suspect_mod == L"NVIDIA" && qa.suspect_file == L"NvTelemetryBridge64.dll", "program and file");
    Require(Contains(qa.headline, en ? L"Suspected program: NVIDIA" : L"의심되는 프로그램: NVIDIA"), "not called a mod");
    Require(Contains(qa.action, en ? L"overlay" : L"오버레이"), "update, reinstall or turn the overlay off");
    Require(!Contains(qa.action, en ? L"Disable or update" : L"모드를 끄거나"), "not mod advice");
    Require(!Contains(qa.action, en ? L"verify its version and requirements" : L"버전·선행 모드를 점검"),
      "overlay advice stays distinct from the ordinary mod action");
    RequirePlainWords(qa, "external software");
  }
}

void TestKnownIssueUsesItsFix()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.exc_code = 0xE06D7363u;
    r.fault_module_filename = L"KERNELBASE.dll";
    r.fault_module_path = L"C:\\Windows\\System32\\KERNELBASE.dll";
    skydiag::dump_tool::SignatureMatch sig{};
    sig.id = "CONTENT_CATALOG_FORMAT_MISMATCH";
    sig.scope = "root_cause";
    sig.confidence_level = i18n::ConfidenceLevel::kMedium;
    sig.recommendations.push_back(en
      ? L"[Known cause] Move ContentCatalog.txt to the Recycle Bin and start the game again. It can come back."
      : L"[알려진 원인] ContentCatalog.txt를 휴지통으로 옮긴 뒤 게임을 다시 실행하세요. 다시 생길 수 있습니다.");
    r.signature_match = sig;
    auto ctx = CrashContext(en, r.fault_module_filename);
    ctx.isSystem = true;
    const auto qa = BuildQuickAnswer(r, lang, ctx);
    Require(qa.case_id == "known_issue" && qa.likelihood == "medium", "the known problem leads");
    Require(qa.action == (en ? L"Move ContentCatalog.txt to the Recycle Bin and start the game again."
                             : L"ContentCatalog.txt를 휴지통으로 옮긴 뒤 게임을 다시 실행하세요."),
      "its fix, first sentence, without the tag");
    Require(!qa.why_not_certain.empty(), "Medium keeps a doubt line");

    // A mechanism pattern only says how it crashed: the lead stays.
    sig.scope = "mechanism";
    r.signature_match = sig;
    Require(BuildQuickAnswer(r, lang, ctx).case_id != "known_issue", "no fix for a mechanism");
  }
}

void TestHookStubRaceIsLikely()
{
  AnalysisResult r{};
  r.exc_code = 0x80000003u;
  r.hook_stub_race.detected = true;
  r.hook_stub_race.target_module = L"zzzz_TypeMode.dll";
  r.hook_stub_race.target_mod_name = L"Typing Mode";
  const auto qa = BuildQuickAnswer(r, i18n::Language::kEnglish, CrashContext(true, L""));
  Require(qa.case_id == "hook_stub_race" && qa.likelihood == "high", "the hook's owner");
  Require(qa.suspect_mod == L"Typing Mode" && qa.why_not_certain.empty(), "named, no doubt line");
}

void TestFreezeLockOwnerInGpuDriver()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.freeze_analysis.has_analysis = true;
    r.freeze_analysis.state_id = "lock_owner_wait";
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_lock_owner.tid = 51944;
    r.main_thread_lock_owner.confirmed = true;
    r.main_thread_lock_owner.lock_type = "critical_section";
    r.main_thread_lock_owner.thread_name = L"nv.sl.dlss_g.thread.dlssg";
    r.main_thread_lock_owner.top_module = L"nvwgf2umx.dll";
    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.kind == "freeze" && qa.case_id == "gpu_driver", "the graphics driver side");
    Require(qa.likelihood == "medium" && qa.suspect_file == L"nvwgf2umx.dll", "confirmed owner, driver file");
    Require(Contains(qa.action, en ? L"graphics driver" : L"그래픽 드라이버"), "driver advice");
    Require(Contains(qa.action, en ? L"frame generation" : L"프레임 생성"), "test without frame generation");
    Require(!Contains(qa.headline, en ? L"Suspected mod" : L"의심되는 모드"), "a driver is not a mod");
    RequirePlainWords(qa, "gpu lock owner");

    // A lock owner in a plugin names that plugin.
    r.main_thread_lock_owner.top_module = L"SomePlugin.dll";
    r.main_thread_lock_owner.top_mod_name = L"Some Plugin";
    const auto plugin = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(plugin.case_id == "lock_owner" && plugin.suspect_mod == L"Some Plugin", "the owner's plugin");
  }
}

void TestCrashLoggerThreadDumpDeadlock()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.freeze_analysis.has_analysis = true;
    r.freeze_analysis.state_id = "crash_logger_thread_dump_deadlock";
    r.main_thread_lock_owner.tid = 51944;
    r.main_thread_lock_owner.confirmed = true;
    r.main_thread_lock_owner.top_module = L"nvwgf2umx.dll";
    r.main_thread_lock_owner.blocked_without_wait_object = true;
    r.main_thread_lock_owner.context_switches_stable = true;
    r.main_thread_lock_owner.ip_state = "not_after_syscall";
    auto& deadlock = r.crash_logger_thread_dump_deadlock;
    deadlock.detected = true;
    deadlock.crash_logger_tid = 54776;
    deadlock.crash_logger_module = L"CrashLogger.dll";
    deadlock.thread_dump_truncated = true;
    deadlock.thread_dump_before_capture = true;
    deadlock.freeze_started_after_thread_dump = true;
    deadlock.thread_dump_stopped_before_capture = true;
    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.case_id == "crash_logger_thread_dump" && qa.likelihood == "high", "Crash Logger's thread dump");
    Require(qa.suspect_file == L"CrashLogger.dll", "Crash Logger's file");
    Require(Contains(qa.action, en ? L"Don't press Crash Logger's thread dump hotkey" : L"스레드 덤프 단축키를 누르지 마세요"),
      "do not press the hotkey");
    Require(!Contains(qa.action, en ? L"graphics driver" : L"그래픽 드라이버"), "not the driver advice");
    RequirePlainWords(qa, "thread dump deadlock");
  }
}

// The 2026-10-22 freeze: the main thread waited in the engine for game thread
// 19588, which ran engine code five frames above SkyrimUpscaler.dll.
AnalysisResult EngineCallPathHang()
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261022_120435_196.dmp";
  r.freeze_analysis.has_analysis = true;
  r.freeze_analysis.state_id = "freeze_candidate";
  auto& wait = r.main_thread_wait;
  wait.kind = "engine_wait";
  wait.wait_class = "sync";
  wait.waiting_module = L"SkyrimSE.exe";
  wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
  wait.blocked_thread_tid = 19588;
  wait.blocked_module = L"SkyrimUpscaler.dll";
  wait.blocked_mod_name = L"houseCARL - SkyrimUpscalerAIOBuild22";
  wait.blocked_state = "engine_call_path";
  wait.blocked_top = L"SkyrimSE.exe";
  wait.blocked_path_modules = { L"SkyrimUpscaler.dll", L"ScrabsPapyrusExtender.dll" };
  SuspectItem s{};
  s.module_filename = L"hdtsmp64.dll";
  s.inferred_mod_name = L"FSMP";
  s.confidence_level = i18n::ConfidenceLevel::kLow;
  r.suspects.push_back(s);
  r.suspects_from_stackwalk = true;
  r.suspects_from_main_thread = true;
  return r;
}

void TestFreezeEngineCallPathNamesNoMod()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = EngineCallPathHang();
    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.kind == "freeze" && qa.likelihood == "none", "no lead from a plugin deep below engine code");
    Require(qa.suspect_mod.empty() && qa.suspect_file.empty(), "the upscaler is not named");

    // The same thread with the plugin on top is the lead, as before.
    r.main_thread_wait.blocked_state = "engine_call_from_plugin";
    r.main_thread_wait.blocked_path_modules.clear();
    const auto lead = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(lead.case_id == "blocked_thread" && lead.suspect_file == L"SkyrimUpscaler.dll", "a near plugin leads");
  }
}

void TestFreezeEngineSpinNan()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = EngineCallPathHang();
    r.freeze_analysis.state_id = "engine_spin_nan";
    auto& spin = r.engine_spin;
    spin.loop_found = true;
    spin.nan_detected = true;
    spin.tid = 19588;
    spin.rip_module = L"SkyrimSE.exe";
    spin.rip_offset = 0xd17465;
    spin.compare = "comiss";
    spin.nan_register = "xmm0";
    spin.call_path_modules = r.main_thread_wait.blocked_path_modules;
    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.kind == "freeze" && qa.case_id == "engine_spin_nan", "the engine NaN loop");
    Require(qa.likelihood == "medium", "medium");
    Require(qa.suspect_mod.empty() && qa.suspect_file.empty(), "no single mod");
    Require(Contains(qa.headline, en ? L"became NaN (not a number), so the engine kept repeating the same calculation"
                                     : L"게임 계산 값이 숫자가 아닌 값(NaN)이 되어, 엔진이 같은 계산을 끝없이 반복하다 멈췄습니다"),
      "plain words");
    const std::wstring_view safeAction = en
      ? L"If you recently added or changed any combat, animation, AI/pathing, or actor-movement mods yourself, check "
        L"those changes first; if you are using an unmodified modlist, avoid disabling mods blindly and share this "
        L"report for help."
      : L"최근에 직접 추가하거나 바꾼 모드 중 전투·애니메이션·AI/길찾기 관련 모드가 있다면 그 변경을 먼저 점검하고, "
        L"모드팩 기본 상태라면 임의로 끄지 말고 이 리포트를 공유해 보세요.";
    const std::wstring_view callPathAction = en
      ? L" The mods seen on the stuck task (SkyrimUpscaler.dll, ScrabsPapyrusExtender.dll) only called into the game "
        L"there, so there is no need to remove them for this."
      : L" 멈춘 작업에서 함께 보인 모드(SkyrimUpscaler.dll, ScrabsPapyrusExtender.dll)는 게임 기능을 불렀을 뿐이라 "
        L"이것 때문에 뺄 필요는 없습니다.";
    Require(qa.action == std::wstring(safeAction).append(callPathAction),
      "the NaN action includes safe checks and the existing call-path caveat");
    RequireNoDisableInstructions(qa.action);

    auto noCallPath = r;
    noCallPath.engine_spin.call_path_modules.clear();
    const auto withoutCallPath = BuildQuickAnswer(noCallPath, lang, FreezeContext(en));
    Require(withoutCallPath.action == safeAction, "only the safe checks appear when the call path is empty");
    RequireNoDisableInstructions(withoutCallPath.action);
    Require(!qa.why_not_certain.empty(), "why not certain");
    RequirePlainWords(qa, "engine spin nan");

    // The summary sentence says the same, and names no mod as the cause.
    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, L"SkyrimSE.exe+0xd17465") && Contains(r.summary_sentence, L"xmm0"),
      "the summary names the loop");
    Require(r.quick_answer.case_id == "engine_spin_nan", "built with the summary");
    bool mainThreadFirst = false;
    for (const auto& rec : r.recommendations) {
      if (rec.rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0) {
        mainThreadFirst = Contains(rec, L"NaN");
        break;
      }
    }
    Require(mainThreadFirst, "the [Main thread] advice is the NaN loop");
  }
}

// ADR-0021: two worker threads deadlocked on the engine's spin locks (the
// FreezeLogger capture's shape). No mod is named; the summary JSON and the
// report carry the waits and the cycle; with the 1.5.97 pattern known, its
// fix leads.
AnalysisResult EngineLockDeadlockHang()
{
  auto r = EngineCallPathHang();
  r.main_thread_wait.blocked_thread_tid = 0;
  r.main_thread_wait.blocked_module.clear();
  r.main_thread_wait.blocked_state.clear();
  r.main_thread_wait.blocked_path_modules.clear();
  r.freeze_analysis.state_id = "engine_lock_deadlock";
  r.freeze_analysis.confidence_level = i18n::ConfidenceLevel::kMedium;
  auto& deadlock = r.engine_lock_deadlock;
  deadlock.detected = true;
  deadlock.module = L"SkyrimSE.exe";
  deadlock.cycle = {
    { 5096u, 0x2f3b8e8ull, "spin", 18456u },
    { 18456u, 0x2eff8e0ull, "spin", 5096u },
  };
  skydiag::dump_tool::GameLockWaitThread a{};
  a.tid = 5096;
  a.wait_module = L"SkyrimSE.exe";
  a.wait_offset = 0x132c5a;
  a.frames = { { L"SkyrimSE.exe", 0x132c5a }, { L"SkyrimSE.exe", 0x6d9750 } };
  a.candidates = { { L"RSP+88", 0x2f3b8e8ull, "spin", 18456u, 1u, true } };
  auto b = a;
  b.tid = 18456;
  b.frames = { { L"SkyrimSE.exe", 0x132c5a }, { L"SkyrimSE.exe", 0x296c3d } };
  b.candidates = { { L"RSP+40", 0x2eff8e0ull, "spin", 5096u, 1u, true } };
  skydiag::dump_tool::GameLockWaitThread quiet{};  // waiting, but nothing held: not listed
  quiet.tid = 777;
  quiet.wait_module = L"SkyrimSE.exe";
  quiet.wait_offset = 0x132c5a;
  r.game_lock_waits = { a, b, quiet };
  return r;
}

void TestFreezeEngineLockDeadlock()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = EngineLockDeadlockHang();
    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.kind == "freeze" && qa.case_id == "engine_lock_deadlock", "the engine lock deadlock");
    Require(qa.likelihood == "medium", "medium");
    Require(qa.suspect_mod.empty() && qa.suspect_file.empty(), "no single mod");
    Require(Contains(qa.headline, en ? L"waiting on the game engine's own locks" : L"게임 엔진 자체 잠금을 기다리다"),
      "plain words");
    Require(!Contains(qa.headline, L"hdtsmp") && !Contains(qa.action, L"hdtsmp"), "no stack mod named");
    Require(!qa.why_not_certain.empty(), "why not certain");
    RequirePlainWords(qa, "engine lock deadlock");

    BuildEvidenceAndSummary(r, lang);
    Require(Contains(r.summary_sentence, L"SkyrimSE.exe+0x2f3b8e8") && Contains(r.summary_sentence, L"5096, 18456"),
      "the summary names the threads and locks");
    Require(r.quick_answer.case_id == "engine_lock_deadlock", "built with the summary");
    bool mainThread = false;
    for (const auto& rec : r.recommendations) {
      if (rec.rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0) {
        mainThread = Contains(rec, L"5096, 18456");
        break;
      }
    }
    Require(mainThread, "the [Main thread] advice is the deadlock");
    for (const auto& rec : r.recommendations) {
      Require(!Contains(rec, L"FSMP") && !Contains(rec, L"hdtsmp64.dll' "), "no stack mod advice");
    }
    bool evidence = false;
    for (const auto& e : r.evidence) {
      evidence = evidence || (Contains(e.details, L"waits at SkyrimSE.exe+0x132c5a") ||
                              Contains(e.details, L"대기 위치: SkyrimSE.exe+0x132c5a"));
    }
    Require(evidence, "the evidence lists the threads' wait sites");

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
    const auto& freeze = summary["freeze_analysis"];
    Require(freeze.contains("game_lock_waits") && freeze["game_lock_waits"].size() == 2u, "two waits listed");
    const auto& w0 = freeze["game_lock_waits"][0];
    Require(w0["tid"] == 5096 && w0["wait_site"] == "SkyrimSE.exe+0x132c5a" && w0["frames"].size() == 2u,
      "wait site and frames");
    const auto& c0 = w0["candidate_locks"][0];
    Require(c0["rva"] == "0x2f3b8e8" && c0["kind"] == "spin" && c0["owner_tid"] == 18456 && c0["count"] == 1 &&
              c0["owner_waiting"] == true && c0["location"] == "RSP+88",
      "the candidate lock");
    const auto& deadlock = freeze["engine_lock_deadlock"];
    Require(deadlock["kind"] == "cycle" && deadlock["threads"] == nlohmann::json::array({ 5096, 18456 }) &&
              deadlock["cycle"].size() == 2u && deadlock["cycle"][1]["lock"] == "SkyrimSE.exe+0x2eff8e0" &&
              deadlock["known_pattern"] == "",
      "the deadlock in the JSON");
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
    Require(report.find("  game_lock_wait tid=5096 main_thread=0 site=SkyrimSE.exe+0x132c5a "
                        "lock=RSP+88:0x2f3b8e8:spin:owner=18456:count=1:owner_waiting") != std::string::npos,
      "the report line");
    Require(report.find("engine_lock_deadlock threads=5096, 18456") != std::string::npos, "the report deadlock line");
    Require(report.find("tid=777") == std::string::npos, "a wait with nothing held is not listed");
  }

  // A known pattern of one thread waiting on its own lock: no "each other".
  {
    auto r = EngineLockDeadlockHang();
    r.engine_lock_deadlock.cycle.clear();
    r.engine_lock_deadlock.known_pattern = "CELL_LOAD_READ_WRITE_SELF_DEADLOCK_1_5_97";
    r.engine_lock_deadlock.pattern_tids = { 42u };
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    Require(Contains(r.summary_sentence, L"game threads 42 could not go on") &&
              Contains(r.summary_sentence, L"(CELL_LOAD_READ_WRITE_SELF_DEADLOCK_1_5_97)") &&
              !Contains(r.summary_sentence, L"another of them"),
      "the known pattern in the summary");
    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
    Require(summary["freeze_analysis"]["engine_lock_deadlock"]["kind"] == "known_pattern" &&
              summary["freeze_analysis"]["engine_lock_deadlock"]["threads"] == nlohmann::json::array({ 42 }),
      "known_pattern in the JSON");
  }

  // Without the lock memory (dumps before this): no new fields.
  AnalysisResult old = EngineCallPathHang();
  BuildEvidenceAndSummary(old, i18n::Language::kEnglish);
  const auto oldSummary =
    skydiag::dump_tool::BuildSummaryJson(old, std::filesystem::temp_directory_path(), L"stem", false);
  Require(!oldSummary["freeze_analysis"].contains("game_lock_waits") &&
            !oldSummary["freeze_analysis"].contains("engine_lock_deadlock"),
    "additive only");

  // The known 1.5.97 pattern: its fix comes first.
  skydiag::dump_tool::SignatureDatabase db;
  Require(db.LoadFromJson(std::filesystem::path(__FILE__).parent_path().parent_path() / "dump_tool" / "data" /
                          "crash_signatures.json"),
    "the bundled signatures load");
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = EngineLockDeadlockHang();
    r.game_version = "1.5.97.0";
    skydiag::dump_tool::SignatureMatchInput input{};
    input.game_version = r.game_version;
    input.freeze_state = r.freeze_analysis.state_id;
    input.game_lock_threads = {
      { 5096u, { { L"SkyrimSE.exe", 0x132c5a }, { L"SkyrimSE.exe", 0x6d9750 }, { L"SkyrimSE.exe", 0x297ddb },
                 { L"SkyrimSE.exe", 0x2971a4 } } },
      { 18456u, { { L"SkyrimSE.exe", 0x132c5a }, { L"SkyrimSE.exe", 0x296c3d }, { L"SkyrimSE.exe", 0x6025fb },
                  { L"SkyrimSE.exe", 0x6ef480 } } },
    };
    input.game_lock_cycle_tids = { 5096u, 18456u };
    input.read_game_lock = [](std::uint64_t rva, std::uint32_t& w0, std::uint32_t& w1) {
      w1 = 1u;
      w0 = rva == 0x2eff8e0ull ? 5096u : (rva == 0x2f3b8e8ull ? 18456u : 0u);
      return w0 != 0u;
    };
    r.signature_match = db.Match(input, !en);
    Require(r.signature_match && r.signature_match->id == "WORKER_SPINLOCK_ABBA_DEADLOCK_1_5_97", "the known deadlock");
    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.case_id == "known_issue" && r.quick_answer.likelihood == "high", "a known one");
    Require(Contains(r.quick_answer.action, L"WorkerSpinLockFix"), "install the fix");
    Require(Contains(r.summary_sentence, L"[WORKER_SPINLOCK_ABBA_DEADLOCK_1_5_97]"), "the summary names it");
    Require(!r.recommendations.empty() && r.recommendations[0].rfind(en ? L"[Known cause]" : L"[알려진 원인]", 0) == 0 &&
              Contains(r.recommendations[0], L"[phase4_defer]"),
      "the fix and its setting come first");
  }
}

void TestFreezeConfirmedEngineLockDeadlock()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = EngineLockDeadlockHang();
    auto& deadlock = r.engine_lock_deadlock;
    deadlock.kind = "confirmed_cycle";
    deadlock.participants = { 5096, 18456 };
    deadlock.bystanders = { { 777, 0x250000100, std::nullopt, "read" } };
    skydiag::dump_tool::GameLockHolderFrame holder{ { L"SkyrimSE.exe", 0x18234A }, 12720, 0x6A };
    auto& first = deadlock.cycle[0];
    first.lock_rva.reset();
    first.lock_address = 0x25000002C;
    first.kind = "rw_read";
    first.held_as = "read";
    first.evidence = "read_scope";
    first.holder_frame = holder;
    first.wants = "write";
    first.caller = { L"SkyrimSE.exe", 0x1820EF };
    auto& second = deadlock.cycle[1];
    second.lock_rva.reset();
    second.lock_address = 0x250000100;
    second.kind = "rw_write";
    second.held_as = "write";
    second.evidence = "lock_word";

    auto& writer = r.game_lock_waits[0];
    writer.candidates[0].address = 0x142F3B8E8;
    writer.wait_lock = { true, "LockForWrite", "RDI", first.lock_address, std::nullopt, "read", 0, 1,
      { L"SkyrimSE.exe", 0x1820EF } };
    writer.confirmed_candidates = { { L"RDI", std::nullopt, "rw_read", 18456, 1, true,
      first.lock_address, "read_scope", holder } };

    skydiag::dump_tool::DumpObject a{}, b{}, farther{};
    a.address = 0x25000000C;
    a.type_name = L"ReadObject";
    b.address = 0x2500000F8;
    b.type_name = L"WriteObject";
    farther.address = 0x250000080;
    farther.type_name = L"FartherObject";
    r.freeze_thread_objects = { { 5096, { "engine_lock_deadlock" }, { farther, b, a } } };
    BuildEvidenceAndSummary(r, lang);
    const auto& text = r.summary_sentence;
    Require(r.quick_answer.case_id == "engine_lock_deadlock" &&
              Contains(r.quick_answer.why_not_certain, L"ID 12720+0x6a"),
      "The quick answer explains the read ownership evidence");
    Require(Contains(text, en
        ? L"thread 5096 held 0x250000100 (possibly WriteObject+0x8) for write and waited for 0x25000002c (possibly ReadObject+0x20); "
          L"thread 18456 likely held 0x25000002c for read and waited for 0x250000100."
        : L"스레드 5096이 0x250000100(추정 위치 WriteObject+0x8)을 쓰기로 쥔 채 0x25000002c(추정 위치 ReadObject+0x20)를 기다렸고, "
          L"스레드 18456이 0x25000002c를 읽기용으로 보유한 것으로 추정되며 0x250000100을 기다렸습니다."),
      "Each thread has its held lock and its wait, and object names appear only at first mention");
    const std::wstring bystander = en
      ? L"Thread 777 also waited for 0x250000100 but is outside the cycle, so it is not the cause."
      : L"스레드 777도 0x250000100을 기다렸지만 순환 밖이라 원인이 아닙니다.";
    Require(Contains(text, bystander), "The summary explains the bystander's role");
    Require(Contains(text, bystander + (en
        ? L" No mod is shown to have caused it; mods on those threads' stacks were only on the call path. (Confidence: "
        : L" 어느 모드가 일으켰다는 근거는 없으며, 그 스레드들 스택의 모드는 호출 경로에 있었을 뿐입니다. (신뢰도: ")),
      "The confirmed summary explains the call path before its confidence");

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
    const auto& freeze = summary.at("freeze_analysis");
    const auto& cycle = freeze.at("engine_lock_deadlock");
    Require(cycle["kind"] == "confirmed_cycle" && cycle["threads"] == nlohmann::json::array({ 5096, 18456 }) &&
              cycle["bystanders"][0]["tid"] == 777 && cycle["bystanders"][0]["wants"] == "read",
      "Confirmed participants and bystanders in JSON");
    const auto& edge = cycle["cycle"][0];
    Require(edge["lock_address"] == "0x25000002c" && edge["held_as"] == "read" && edge["evidence"] == "read_scope" &&
              !edge.contains("lock_rva") && edge["holder_frame"]["id"] == 12720 && edge["holder_frame"]["id_offset"] == "0x6a",
      "The cycle includes the heap address and the scope proof");
    Require(edge["wants"] == "write" && edge["owner_inferred"] == true &&
              edge["caller"] == "SkyrimSE.exe+0x1820ef" && edge["nearby_object"]["type"] == "ReadObject" &&
              edge["nearby_object"]["basis"] == "address_proximity" && edge["nearby_object"]["offset"] == "0x20" &&
              edge["nearby_object"]["seen_by_waiter"] == true && edge["nearby_object"]["seen_by_owner"] == false &&
              cycle["cycle"][1]["owner_inferred"] == false, "wait direction, object provenance and inference");
    const auto& wait = freeze.at("game_lock_waits")[0];
    Require(wait["wait_lock"]["register"] == "RDI" && wait["wait_lock"]["function"] == "LockForWrite" &&
              wait["wait_lock"]["caller"] == "SkyrimSE.exe+0x1820ef" && !wait["wait_lock"].contains("rva") &&
              wait["candidate_locks"][0]["evidence"] == "stack_value" &&
              wait["candidate_locks"][1]["evidence"] == "read_scope",
      "Verified wait fields and the origin of each candidate");
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
    Require(report.find("kind=confirmed_cycle bystanders=777") != std::string::npos &&
              report.find(":read_scope wait_lock=LockForWrite:0x25000002c:read") != std::string::npos,
      "The report contains the verified wait and the bystander");
  }
}

void TestConfirmedBystanderLockRva()
{
  auto r = EngineLockDeadlockHang();
  auto& deadlock = r.engine_lock_deadlock;
  deadlock.kind = "confirmed_cycle";
  deadlock.participants = { 5096, 18456 };
  for (auto& edge : deadlock.cycle) {
    edge.lock_address = 0x140000000ull + *edge.lock_rva;
    edge.kind = "rw_write";
    edge.held_as = "write";
    edge.evidence = "lock_word";
  }
  const auto& waited = deadlock.cycle.back();
  deadlock.bystanders = { { 777, waited.lock_address, waited.lock_rva, "read" } };

  const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
  const auto& bystander = summary.at("freeze_analysis").at("engine_lock_deadlock").at("bystanders").at(0);
  Require(bystander.contains("lock_rva") && bystander["lock_rva"] == "0x2eff8e0",
    "A confirmed bystander waiting on an image lock has a hexadecimal lock_rva");
}

// The same loop at SkyrimSE.exe+0xd17465 on 1.6.1170 is a known AI pathing
// freeze (crash_signatures.json): the quick answer names its fix, or, with the
// fix already loaded, says to update it or tell its author.
void TestFreezeKnownAiPathingFix()
{
  skydiag::dump_tool::SignatureDatabase db;
  Require(db.LoadFromJson(std::filesystem::path(__FILE__).parent_path().parent_path() / "dump_tool" / "data" /
                          "crash_signatures.json"),
    "the bundled signatures load");
  for (const bool fixLoaded : { false, true }) {
    for (const auto lang : kLanguages) {
      const bool en = lang == i18n::Language::kEnglish;
      auto r = EngineCallPathHang();
      r.game_version = "1.6.1170.0";
      r.freeze_analysis.state_id = "engine_spin_nan";
      auto& spin = r.engine_spin;
      spin.loop_found = true;
      spin.nan_detected = true;
      spin.tid = 19588;
      spin.rip_module = L"SkyrimSE.exe";
      spin.rip_offset = 0xd17465;
      spin.compare = "comiss";
      spin.nan_register = "xmm0";
      spin.call_path_modules = r.main_thread_wait.blocked_path_modules;
      skydiag::dump_tool::SignatureMatchInput input{};
      input.game_version = r.game_version;
      input.freeze_state = r.freeze_analysis.state_id;
      input.freeze_loop_module = spin.rip_module;
      input.freeze_loop_offset = spin.rip_offset;
      input.loaded_modules = { L"SkyrimSE.exe", L"SkyrimUpscaler.dll" };
      if (fixLoaded) {
        input.loaded_modules.push_back(L"TMS_AIPathingFreezeFix.dll");
      }
      r.signature_match = db.Match(input, !en);
      Require(r.signature_match && r.signature_match->id == "AI_PATHING_FREEZE_1_6_1170", "the known freeze");

      const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
      Require(qa.kind == "freeze" && qa.case_id == "known_issue", "still a freeze, a known one");
      Require(qa.likelihood == "medium" && qa.likelihood_text == (en ? L"possible" : L"가능성 중간"), "medium");
      Require(qa.headline == (en ? L"The game froze. It matches a known AI pathing freeze."
                                 : L"게임이 멈췄습니다(프리징). 알려진 AI 길찾기 프리징과 일치합니다."),
        "the headline names the known freeze");
      Require(qa.why_not_certain == (en
          ? L"Only one player has confirmed this fix so far, and other causes can produce the same loop."
          : L"이 해결 방법은 사용자 한 명이 확인했을 뿐이고, 다른 원인으로도 같은 반복이 생길 수 있습니다."),
        "other causes can make the same loop");
      if (!fixLoaded) {
        Require(qa.action == (en ? L"Install \"AI Pathing Freeze Fix\" (Nexus mod 190049) with your mod manager, then play again."
                                 : L"모드 관리자로 \"AI Pathing Freeze Fix\"(Nexus 모드 190049)를 설치한 뒤 다시 플레이해 보세요."),
          "install the fix");
      } else {
        Require(qa.action == (en ? L"AI Pathing Freeze Fix is already loaded, but this freeze still happened: check for an "
                                   L"update, or tell its author and share this report."
                                 : L"AI Pathing Freeze Fix가 이미 로드되어 있는데도 이 프리징이 일어났으니, 새 버전이 있는지 "
                                   L"확인하거나 이 리포트와 함께 제작자에게 알려 주세요."),
          "already loaded: update or report");
      }
      Require(!Contains(qa.headline, L"SkyrimUpscaler") && !Contains(qa.action, L"SkyrimUpscaler"), "no other mod named");
      RequirePlainWords(qa, "known ai pathing freeze");

      // The summary and the first recommendation say the same.
      BuildEvidenceAndSummary(r, lang);
      Require(r.quick_answer.case_id == "known_issue", "built with the summary");
      Require(Contains(r.summary_sentence, L"[AI_PATHING_FREEZE_1_6_1170]") &&
                Contains(r.summary_sentence, L"SkyrimSE.exe+0xd17465"),
        "the summary names the known freeze and the loop");
      Require(Contains(r.summary_sentence, en ? L"was already loaded" : L"이미 로드되어 있었습니다") == fixLoaded,
        "the summary says when the fix was loaded");
      Require(!r.recommendations.empty() &&
                r.recommendations[0].rfind(en ? L"[Known cause]" : L"[알려진 원인]", 0) == 0 &&
                Contains(r.recommendations[0], L"https://www.nexusmods.com/skyrimspecialedition/mods/190049"),
        "the fix with its Nexus link comes first");
    }
  }
}

skydiag::dump_tool::DumpObject FormObject(
  std::wstring location,
  std::wstring type,
  std::wstring name,
  std::uint32_t formId,
  std::vector<std::wstring> files)
{
  skydiag::dump_tool::DumpObject o{};
  o.location = std::move(location);
  o.type_name = std::move(type);
  o.name = std::move(name);
  o.is_form = true;
  o.form_id = formId;
  o.source_files = std::move(files);
  return o;
}

// ADR-0010 addendum: the objects the stuck thread held are a clue after the
// doubt; the lead, its likelihood and the candidates stay as they were.
void TestFreezeObjectClue()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = EngineCallPathHang();
    r.freeze_analysis.state_id = "engine_spin_nan";
    r.engine_spin.loop_found = true;
    r.engine_spin.nan_detected = true;
    r.engine_spin.tid = 19588;
    r.engine_spin.rip_module = L"SkyrimSE.exe";
    r.engine_spin.rip_offset = 0xd17465;
    r.engine_spin.compare = "comiss";
    r.engine_spin.nan_register = "xmm0";
    const auto before = BuildQuickAnswer(r, lang, FreezeContext(en));

    // Objects on another thread say nothing about the loop.
    skydiag::dump_tool::FreezeThreadObjects mainThread{};
    mainThread.tid = 7;
    mainThread.roles = { "main" };
    mainThread.objects = { FormObject(L"RCX", L"PlayerCharacter", L"Prisoner", 0x14u, { L"Skyrim.esm" }) };
    r.freeze_thread_objects.push_back(mainThread);
    Require(BuildQuickAnswer(r, lang, FreezeContext(en)).why_not_certain == before.why_not_certain,
      "only the verdict thread's objects count");

    skydiag::dump_tool::FreezeThreadObjects spin{};
    spin.tid = 19588;
    spin.roles = { "blocked_thread", "engine_spin" };
    skydiag::dump_tool::DumpObject pathing{};
    pathing.location = L"RBX";
    pathing.type_name = L"BSPathingRequest";
    pathing.module = L"SkyrimSE.exe";
    spin.objects = { pathing,
      FormObject(L"R14", L"Character", L"Lydia", 0xFF0036F8u, {}),
      FormObject(L"RSP+40", L"TESObjectCELL", L"", 0x0000A2C4u, { L"Skyrim.esm" }) };
    spin.objects[1].has_base_object = true;
    spin.objects[1].base_type_name = L"TESNPC";
    spin.objects[1].base_form_id = 0x000A2C94u;
    spin.objects[1].base_source_files = { L"Skyrim.esm", L"MyFollower.esp" };
    r.freeze_thread_objects.push_back(spin);

    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    const std::wstring clue = (en ? L"The stuck calculation was handling: " : L"멈춘 계산이 다루던 대상: ") +
      std::wstring(L"Character \"Lydia\" (FormID 0xFF0036F8, base TESNPC 0x000A2C94 Skyrim.esm -> MyFollower.esp).");
    Require(qa.why_not_certain == before.why_not_certain + L" " + clue, "the first form, after the doubt");
    Require(qa.case_id == before.case_id && qa.likelihood == before.likelihood && qa.headline == before.headline &&
              qa.action == before.action && qa.suspect_mod.empty() && qa.suspect_file.empty(),
      "the answer is otherwise unchanged and names no mod");

    BuildEvidenceAndSummary(r, lang);
    bool evidence = false;
    for (const auto& e : r.evidence) {
      if (Contains(e.title, en ? L"stuck thread's registers" : L"멈춘 스레드의 레지스터")) {
        evidence = e.confidence_level == i18n::ConfidenceLevel::kLow &&
          Contains(e.details, L"R14: Character \"Lydia\" [0xFF0036F8] (base TESNPC [0x000A2C94] Skyrim.esm -> MyFollower.esp)");
      }
    }
    Require(evidence, "a low evidence item lists the thread's objects");
    for (const auto& candidate : r.actionable_candidates) {
      Require(candidate.module_filename != L"MyFollower.esp", "a plugin that defines a form is not a candidate");
    }
    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::path(L"C:\\Logs"), L"stem", true);
    const auto& verdict = summary["freeze_analysis"]["verdict_thread_object"];
    Require(verdict["tid"] == 19588u && verdict["type"] == "Character" && verdict["form_id"] == 0xFF0036F8u,
      "the summary names the verdict thread's form");
    Require(summary["freeze_analysis"]["thread_objects"].size() == 2u, "every thread with objects");

    // The lock owner of a lock-owner wait is the thread the verdict is about.
    AnalysisResult owner{};
    owner.freeze_analysis.has_analysis = true;
    owner.freeze_analysis.state_id = "lock_owner_wait";
    owner.main_thread_wait.kind = "engine_wait";
    owner.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    owner.main_thread_lock_owner.tid = 51944;
    owner.main_thread_lock_owner.confirmed = true;
    owner.main_thread_lock_owner.top_module = L"nvwgf2umx.dll";
    skydiag::dump_tool::FreezeThreadObjects held{};
    held.tid = 51944;
    held.roles = { "lock_owner" };
    held.objects = { FormObject(L"RDI", L"TESObjectREFR", L"", 0x0001A332u, { L"Skyrim.esm" }) };
    owner.freeze_thread_objects.push_back(held);
    const auto gpu = BuildQuickAnswer(owner, lang, FreezeContext(en));
    Require(gpu.case_id == "gpu_driver" &&
              Contains(gpu.why_not_certain, (en ? L"The stuck thread was handling: " : L"멈춘 스레드가 다루던 대상: ") +
                std::wstring(L"TESObjectREFR (FormID 0x0001A332, Skyrim.esm).")),
      "the lock owner's form");
  }
}

AnalysisResult ModalHang(bool callerResolved)
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261005_155303_207.dmp";
  auto& modal = r.modal_dialog_wait;
  modal.detected = true;
  modal.window_evidence = true;
  modal.stack_evidence = true;
  modal.dialog_title = L"SmoothCam.dll";
  modal.address_library_issue = "plugin_incompatible";
  if (callerResolved) {
    modal.caller_module_filename = L"SmoothCam.dll";
    modal.caller_inferred_mod_name = L"SmoothCam";
    modal.caller_kind = "plugin";
  }
  r.freeze_analysis.has_analysis = true;
  r.freeze_analysis.state_id = "modal_dialog_wait";
  return r;
}

void RequireModalAction(const QuickAnswer& answer, bool en, const wchar_t* step, const char* message)
{
  const std::wstring readWindow = en
    ? L"Read the window the game showed (it may be behind the game window). "
    : L"게임이 띄운 오류 창(게임 창 뒤에 있을 수 있음)에 적힌 내용을 먼저 확인하세요. ";
  const wchar_t* modlistAdvice = en
    ? L" If you are using a modlist, avoid disabling the mod blindly and share this report when asking for help."
    : L" 모드팩을 쓰는 중이라면 임의로 끄지 말고 이 리포트를 공유해 확인해 보세요.";
  Require(answer.action == readWindow + step + modlistAdvice, message);
}

void TestModalDialog()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto unresolved = BuildQuickAnswer(ModalHang(false), lang, FreezeContext(en));
    Require(unresolved.case_id == "modal_dialog" && unresolved.likelihood == "none", "the dialog, no opener");
    Require(Contains(unresolved.headline, L"\"SmoothCam.dll\""), "the dialog's title");
    Require(unresolved.action.rfind(en ? L"Read the window the game showed" : L"게임이 띄운 오류 창", 0) == 0,
      "read the dialog first");
    Require(Contains(unresolved.action, en ? L"game version" : L"게임 버전"), "what the dialog says");
    RequireModalAction(unresolved, en,
      en ? L"The window says the mod named there does not support your game version. Update that mod to a compatible version."
         : L"창에 적힌 모드가 지금 게임 버전을 지원하지 않으므로, 그 모드를 게임 버전에 맞는 버전으로 업데이트하세요.",
      "unnamed version issue: read the dialog, update the mod, and share the report if using a modlist");
    RequirePlainWords(unresolved, "modal dialog");

    const auto resolved = BuildQuickAnswer(ModalHang(true), lang, FreezeContext(en));
    Require(resolved.suspect_mod == L"SmoothCam" && resolved.likelihood == "high", "the plugin that opened it");
  }
}

// No opener on the stack, but the dialog's title is the plugin's file name
// (the 2026-10-05 SmoothCam hang): the quick answer, the summary, the next
// action and the recommendations name the same mod.
void TestModalDialogNamedModule()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = ModalHang(false);
    r.game_version = "1.6.1170.0";
    auto& modal = r.modal_dialog_wait;
    modal.stack_evidence = false;
    modal.dialog_text = L"REL/ID.h(223): Unsupported address library format: 2 / This means this script extender "
                        L"plugin is incompatible with the address library available for this version of the game";
    modal.named_module_filename = L"SmoothCam.dll";
    modal.named_mod_name = L"SmoothCam";
    modal.named_module_source = "title";
    modal.named_module_level = i18n::ConfidenceLevel::kHigh;
    modal.named_module_version_issue = true;

    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.case_id == "modal_dialog" && qa.likelihood == "high", "the mod the dialog names, high");
    Require(qa.suspect_mod == L"SmoothCam" && qa.suspect_file == L"SmoothCam.dll", "its mod and file");
    Require(Contains(qa.headline, en ? L"Suspected mod: SmoothCam (SmoothCam.dll)"
                                     : L"의심되는 모드: SmoothCam (SmoothCam.dll)"),
      "the headline names it");
    RequireModalAction(qa, en,
      en ? L"Update SmoothCam to a version made for your game version."
         : L"SmoothCam 모드를 지금 게임 버전에 맞는 버전으로 업데이트하세요.",
      "named version issue: read the dialog, update the named mod, and share the report if using a modlist");
    Require(qa.why_not_certain.empty(), "high needs no doubt line");
    RequirePlainWords(qa, "modal dialog named module");

    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.suspect_mod == L"SmoothCam", "built with the summary");
    Require(Contains(r.summary_sentence, en ? L"suspected mod: SmoothCam (SmoothCam.dll) — likely"
                                            : L"의심되는 모드: SmoothCam (SmoothCam.dll) — 가능성 높음"),
      "the summary names it with the same likelihood");
    const auto next = skydiag::dump_tool::SelectNextActionIndex(r.recommendations);
    Require(next < r.recommendations.size() && Contains(r.recommendations[next], L"SmoothCam (SmoothCam.dll)") &&
              Contains(r.recommendations[next], r.quick_answer.action),
      "the next action keeps the named file and includes the quick answer verbatim for viewer deduplication");
    bool textKept = false;
    for (const auto& rec : r.recommendations) {
      textKept = textKept || Contains(rec, en ? L"Captured dialog text" : L"캡처된 대화상자 내용");
    }
    Require(textKept, "the dialog text is still pointed at");

    // Named only in the text, with nothing about the game version: medium.
    modal.named_module_source = "text";
    modal.named_module_level = i18n::ConfidenceLevel::kMedium;
    modal.named_module_version_issue = false;
    modal.address_library_issue.clear();
    const auto medium = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(medium.likelihood == "medium" && medium.suspect_mod == L"SmoothCam", "medium from the text");
    Require(!medium.why_not_certain.empty(), "says why it is not certain");
    RequireModalAction(medium, en,
      en ? L"Check the version and requirements for SmoothCam."
         : L"SmoothCam 모드의 버전과 선행 모드를 점검하세요.",
      "named mod: read the dialog, check the named mod, and share the report if using a modlist");
    RequirePlainWords(medium, "modal dialog named in text");
  }
}

// Several loaded mod DLLs, or only DLLs the game did not load: no mod is
// picked; the names are listed in plain words.
void TestModalDialogNamesNoSingleModule()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto several = ModalHang(false);
    several.modal_dialog_wait.dialog_title = L"Error";
    several.modal_dialog_wait.named_loaded_modules = { L"FooPlugin.dll", L"BarPlugin.dll" };
    const auto qa = BuildQuickAnswer(several, lang, FreezeContext(en));
    Require(qa.likelihood == "none" && qa.suspect_mod.empty(), "no single mod");
    Require(Contains(qa.headline, L"FooPlugin.dll, BarPlugin.dll"), "both names listed");
    RequirePlainWords(qa, "several named modules");

    auto unloaded = ModalHang(false);
    unloaded.modal_dialog_wait.dialog_title = L"Error";
    unloaded.modal_dialog_wait.named_unloaded_modules = { L"MissingDep.dll" };
    const auto missing = BuildQuickAnswer(unloaded, lang, FreezeContext(en));
    Require(missing.likelihood == "none", "a file the game did not load is no suspect");
    Require(Contains(missing.headline, en ? L"MissingDep.dll, which the game did not load"
                                          : L"MissingDep.dll은(는) 게임에 로드되지 않은 파일"),
      "says it was not loaded");
    BuildEvidenceAndSummary(unloaded, lang);
    Require(Contains(unloaded.summary_sentence, L"MissingDep.dll"), "the summary lists it too");
  }
}

void TestLoadingFreezeWithoutSuspect()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.freeze_analysis.has_analysis = true;
    r.freeze_analysis.state_id = "loader_stall_likely";
    r.freeze_analysis.blackbox_context.loading_window = true;
    const auto qa = BuildQuickAnswer(r, lang, FreezeContext(en));
    Require(qa.kind == "loading" && qa.case_id == "none", "a loading freeze with no suspect");
    Require(Contains(qa.headline, en ? L"loading screen" : L"로딩 화면"), "says loading");
    Require(Contains(qa.action, en ? L"Share this report" : L"리포트를 함께 공유"), "share the report");
    RequirePlainWords(qa, "loading");
  }
}

void TestFreezeStackScanIsWeak()
{
  AnalysisResult r{};
  r.freeze_analysis.has_analysis = true;
  r.freeze_analysis.state_id = "freeze_candidate";
  SuspectItem s{};
  s.module_filename = L"ExampleMod.dll";
  s.module_path = L"G:\\MO2\\mods\\Example Mod\\SKSE\\Plugins\\ExampleMod.dll";
  s.inferred_mod_name = L"Example Mod";
  s.confidence_level = i18n::ConfidenceLevel::kMedium;
  r.suspects.push_back(s);
  r.suspects_from_stackwalk = false;
  const auto qa = BuildQuickAnswer(r, i18n::Language::kEnglish, FreezeContext(true));
  Require(qa.kind == "freeze" && qa.suspect_mod == L"Example Mod", "the pointer-scan suspect");
  Require(qa.likelihood == "low", "a pointer scan is weak whatever the suspect says");
  Require(Contains(qa.why_not_certain, L"only seen nearby"), "why it is weak");
}

// A loader stall or a deadlock with a suspect from the pointer scan alone (the
// stack walk named no candidate) calls it only seen nearby, at Low, in the
// quick answer and the summary, unless it is a passive hook. A walked suspect
// keeps the stall's wording and grade. An engine-waiting main thread's scan
// suspect stays unnamed.
void TestStallStackScanSuspectIsNearby()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring nearby = en
      ? L"This mod was only seen nearby in memory when the game froze, which is a weak clue."
      : L"이 모드는 게임이 멈출 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다.";
    // The freeze is High and the suspect Medium, so each grade can only come
    // from its own place.
    const std::wstring freezeConf = en ? L" (Confidence: High)" : L" (신뢰도: 높음)";
    for (const auto& stateId : { std::string("loader_stall_likely"), std::string("deadlock_likely") }) {
      const bool deadlock = stateId == "deadlock_likely";
      for (const std::wstring file : { L"skse64_1_6_1170.dll", L"hdtsmp64.dll", L"ExampleMod.dll" }) {
        AnalysisResult r{};
        r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261205_001224_509.dmp";
        r.freeze_analysis.has_analysis = true;
        r.freeze_analysis.state_id = stateId;
        r.freeze_analysis.confidence_level = i18n::ConfidenceLevel::kHigh;
        SuspectItem s{};
        s.module_filename = file;
        s.score = 1u;
        s.confidence_level = i18n::ConfidenceLevel::kMedium;
        s.confidence = i18n::ConfidenceText(lang, s.confidence_level);
        r.suspects.push_back(s);
        r.suspects_from_main_thread = true;

        r.suspects_from_stackwalk = false;
        const auto scan = BuildQuickAnswer(r, lang, FreezeContext(en));
        auto scanned = r;
        BuildEvidenceAndSummary(scanned, lang);
        if (file == L"skse64_1_6_1170.dll") {
          Require(scan.case_id == "none" && scan.suspect_file.empty(), "a scan-only passive hook gives no lead");
          Require(scanned.quick_answer.case_id == "none" && !Contains(scanned.summary_sentence, file),
            "the built quick answer and summary leave the passive hook unnamed");
        } else {
          Require(scan.suspect_file == file && scan.likelihood == "low" && scan.why_not_certain == nearby,
            "a stall's pointer-scan suspect is only seen nearby, at Low");
          const std::wstring scanLead = en
            ? (L" Stack candidate: " + file +
                L" (Low; a weak clue from the pointer scan, as the stack walk named no candidate).")
            : (L" 스택 후보: " + file + L"(낮음, 정식 스택 분석은 후보를 내지 못해 포인터 스캔으로 잡은 약한 단서).");
          Require(Contains(scanned.summary_sentence, scanLead + freezeConf),
            "the summary names the scan suspect as a weak clue at Low, then the freeze's grade");
          Require(scanned.quick_answer.why_not_certain == nearby, "the built quick answer agrees");
        }

        // The main thread sat in an engine wait: its scan suspect is not named.
        auto waiting = r;
        waiting.main_thread_wait.kind = "engine_wait";
        waiting.main_thread_wait.waiting_module = L"SkyrimSE.exe";
        const auto hidden = BuildQuickAnswer(waiting, lang, FreezeContext(en));
        Require(hidden.suspect_file.empty() && hidden.why_not_certain.empty(),
          "an engine-waiting main thread's scan suspect is no lead");
        BuildEvidenceAndSummary(waiting, lang);
        Require(!Contains(waiting.summary_sentence, file), "nor is it in the summary");

        r.suspects_from_stackwalk = true;
        const auto walked = BuildQuickAnswer(r, lang, FreezeContext(en));
        const std::wstring walkedWhy = deadlock
          ? (en ? L"Parts of the game were waiting on each other" : L"게임의 여러 작업이 서로를 기다리다")
          : (en ? L"This mod was busy when the game froze" : L"게임이 멈출 때 이 모드가 동작 중이었지만");
        Require(walked.suspect_file == file && walked.likelihood == "medium" &&
                  Contains(walked.why_not_certain, walkedWhy),
          "a walked suspect keeps the stall's wording and grade");
        BuildEvidenceAndSummary(r, lang);
        const std::wstring walkedLead = deadlock
          ? (en ? (L" The stack of a waiting thread points to " + file + L" (Medium).")
                : (L" 기다리던 스레드의 스택은 " + file + L"을(를) 가리킵니다(중간)."))
          : (en ? (L" Stack candidate: " + file + L" (Medium).") : (L" 스택 후보: " + file + L"(중간)."));
        Require(Contains(r.summary_sentence, walkedLead + freezeConf),
          "the summary keeps the walked wording, the suspect's grade and the freeze's grade");
      }
    }
  }
}

// ADR-0054: whose module the answer names when some threads are deadlocked.
void TestDeadlockAnswerFollowsItsThreads()
{
  using MainThread = skydiag::dump_tool::WaitCycleInfo::MainThread;
  using skydiag::dump_tool::WaitCycleThread;
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult base{};
    base.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261225_184843_081.dmp";
    base.freeze_analysis.has_analysis = true;
    base.freeze_analysis.state_id = "deadlock_likely";
    base.freeze_analysis.confidence_level = i18n::ConfidenceLevel::kMedium;
    base.suspects_from_stackwalk = true;
    base.wait_cycle.cycles = { { WaitCycleThread{ 1000u, "critical_section" }, WaitCycleThread{ 2000u, "mutex" } } };
    const auto withSuspect = [&](std::wstring file, bool fromMainThread, MainThread mainThread) {
      auto r = base;
      SuspectItem s{};
      s.module_filename = std::move(file);
      s.score = 8u;
      s.confidence_level = i18n::ConfidenceLevel::kMedium;
      s.confidence = i18n::ConfidenceText(lang, s.confidence_level);
      r.suspects.push_back(s);
      r.suspects_from_main_thread = fromMainThread;
      r.wait_cycle.main_thread = mainThread;
      return r;
    };

    // The suspect is from the main thread, which is not in the deadlock.
    for (const auto mainThread : { MainThread::kNotLinked, MainThread::kBehindCycle }) {
      auto r = withSuspect(L"OnMainThread.dll", true, mainThread);
      BuildEvidenceAndSummary(r, lang);
      const auto& answer = r.quick_answer;
      Require(answer.case_id == "deadlock" && answer.suspect_file.empty() && answer.likelihood == "medium",
        "a deadlock without a mod is the answer itself");
      RequirePlainWords(answer, "the deadlock answer is in plain words");
      RequireNoDisableInstructions(answer.action);
      for (const auto& text : { r.summary_sentence, answer.headline, answer.why_not_certain }) {
        Require(!Contains(text, L"OnMainThread.dll"), "the main thread's module is not named");
      }
      Require(Contains(answer.why_not_certain, en ? L"not that the game froze because of them" : L"그 때문에 멈췄는지는") ==
                (mainThread == MainThread::kNotLinked),
        "a main thread with no wait to them leaves the link open");
      Require(r.actionable_candidates.empty(), "nor is it a candidate");
      // Not the tip about files two mods provide, which most load orders get.
      r.recommendations.push_back(en ? L"[Conflict] x" : L"[충돌] x");
      Require(r.recommendations[skydiag::dump_tool::SelectNextActionIndex(r.recommendations)].starts_with(
                en ? L"[Deadlock] " : L"[교착] "),
        "the next action is about the deadlock");
      Require(std::any_of(r.evidence.begin(), r.evidence.end(), [&](const auto& item) {
        return Contains(item.details, en ? L"thread 1000 waited for a critical section held by thread 2000"
                                         : L"스레드 1000은(는) 스레드 2000이(가) 쥔 크리티컬 섹션을 기다림") &&
          Contains(item.details, en ? L"thread 2000 waited for a mutex held by thread 1000"
                                    : L"스레드 2000은(는) 스레드 1000이(가) 쥔 뮤텍스를 기다림");
      }), "the evidence says who waited for whom");
    }

    // The suspect is a deadlocked thread's.
    auto member = withSuspect(L"InDeadlock.dll", false, MainThread::kNotLinked);
    member.wait_cycle.cycles[0][1].module_filename = L"InDeadlock.dll";
    BuildEvidenceAndSummary(member, lang);
    Require(member.quick_answer.suspect_file == L"InDeadlock.dll" &&
              Contains(member.quick_answer.why_not_certain, en ? L"this mod was one of them" : L"이 모드도 그중 하나"),
      "a deadlocked thread's module leads");
    Require(Contains(member.summary_sentence, L"InDeadlock.dll"), "in the summary too");
    // Naming a mod does not settle whether the deadlock froze the game.
    for (const auto mainThread :
         { MainThread::kUnknown, MainThread::kInCycle, MainThread::kBehindCycle, MainThread::kNotLinked }) {
      auto r = member;
      r.wait_cycle.main_thread = mainThread;
      BuildEvidenceAndSummary(r, lang);
      Require(Contains(r.quick_answer.why_not_certain, en ? L"not show that the game froze because of them" : L"그 때문에 멈췄는지") ==
                (mainThread == MainThread::kNotLinked || mainThread == MainThread::kUnknown),
        "the answer says when the link to the freeze is open");
      RequirePlainWords(r.quick_answer, "in plain words");
      Require(Contains(r.summary_sentence, en ? L"does not show directly that they froze the game" : L"멈추게 했는지는 덤프에 직접 보이지") ==
                (mainThread == MainThread::kNotLinked),
        "so does the summary");
    }

    // The walks of the deadlocked threads named no mod; one that only lies in
    // the main thread's stack memory is no part of the deadlock.
    auto scanned = withSuspect(L"Nearby.dll", true, MainThread::kInCycle);
    scanned.suspects_from_stackwalk = false;
    BuildEvidenceAndSummary(scanned, lang);
    Require(scanned.quick_answer.case_id == "deadlock" && !Contains(scanned.summary_sentence, L"Nearby.dll") &&
              scanned.actionable_candidates.empty(),
      "a pointer scan names no mod of a deadlock");

    // The main thread is deadlocked, but waited in the game's code: the mod on
    // its stack only called that code (ADR-0009). One WCT pass read the lock.
    auto called = withSuspect(L"OnMainThread.dll", true, MainThread::kInCycle);
    called.suspects[0].confidence_level = i18n::ConfidenceLevel::kLow;
    called.main_thread_wait.kind = "engine_wait";
    called.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    called.main_thread_lock_owner.tid = 2000u;
    called.main_thread_lock_owner.lock_type = "critical_section";
    called.wait_cycle.cycles[0][0].module_filename = L"OnMainThread.dll";
    called.wait_cycle.cycles[0][0].call_path_only = true;
    BuildEvidenceAndSummary(called, lang);
    Require(called.quick_answer.case_id == "deadlock", "a mod on the call path is not the answer");
    for (const auto& text : called.recommendations) {
      Require(!Contains(text, L"OnMainThread.dll"), "no advice is about a mod on the call path");
    }

    // Two mods are in the same deadlock: neither is told apart as the cause.
    auto two = member;
    two.wait_cycle.cycles[0][0].module_filename = L"Other.dll";
    two.wait_cycle.cycles[0][0].mod_name = L"Other Mod";
    BuildEvidenceAndSummary(two, lang);
    Require(two.quick_answer.suspect_file == L"InDeadlock.dll" &&
              Contains(two.quick_answer.why_not_certain, L"Other Mod"),
      "the other mod of the deadlock is named with it");
    // A hook framework is on many threads, so it is not worth a second name.
    two.wait_cycle.cycles[0][0].module_filename = L"EngineFixes.dll";
    two.wait_cycle.cycles[0][0].mod_name = L"Other Mod";
    BuildEvidenceAndSummary(two, lang);
    Require(!Contains(two.quick_answer.why_not_certain, L"Other Mod"), "a hook framework is not");
    // One in another deadlock is not.
    auto apart = member;
    apart.wait_cycle.cycles.push_back({ WaitCycleThread{ 3000u, "mutex", {}, L"Other.dll", L"Other Mod" } });
    BuildEvidenceAndSummary(apart, lang);
    Require(!Contains(apart.quick_answer.why_not_certain, L"Other Mod"), "a mod of another deadlock is not");
  }
}

void TestFreezeStackScanSkipsPassiveHooks()
{
  struct ScanHit
  {
    std::wstring_view file;
    std::uint32_t score;
  };
  constexpr ScanHit skse{ L"skse64_1_6_1170.dll", 8u };
  constexpr ScanHit crashLogger{ L"CrashLoggerSSE.dll", 7u };
  constexpr ScanHit usvfs{ L"usvfs_x64.dll", 6u };
  constexpr ScanHit hdt{ L"hdtsmp64.dll", 2u };
  constexpr ScanHit second{ L"Second.dll", 1u };
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto noMod = en ? L"The tool could not name a mod." : L"원인 모드는 특정하지 못했습니다.";
    const auto nearby = en ? L"only seen nearby" : L"메모리 근처에서 보였을 뿐";
    const auto scanEvidenceTitle = en ? L"Top suspect (stack-scan-based)" : L"스택 스캔 기반 유력 후보";
    const auto noCandidateEvidenceTitle = en
      ? L"Modules the stack scan saw (not cause candidates)"
      : L"스택 스캔에서 본 모듈(원인 후보 아님)";
    for (const std::string_view stateId :
         { "loader_stall_likely", "deadlock_likely", "freeze_ambiguous", "freeze_candidate" }) {
      AnalysisResult noCandidates{};
      noCandidates.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261205_001224_509.dmp";
      noCandidates.freeze_analysis.has_analysis = true;
      noCandidates.freeze_analysis.state_id = stateId;
      noCandidates.freeze_analysis.confidence_level = i18n::ConfidenceLevel::kHigh;
      noCandidates.suspects_from_stackwalk = false;
      noCandidates.suspects_from_main_thread = true;
      BuildEvidenceAndSummary(noCandidates, lang);
      const bool explained = stateId == "loader_stall_likely" || stateId == "deadlock_likely";
      if (!explained) {
        Require(Contains(noCandidates.summary_sentence, en
            ? L"Dump alone isn't enough to identify a candidate. (Confidence: Low)"
            : L"덤프만으로 후보를 특정하기 어렵습니다. (신뢰도: 낮음)"),
          "a general freeze has the no-candidate summary");
      } else {
        const auto explanation = stateId == "deadlock_likely"
          ? (en ? L"deadlock is the main interpretation" : L"데드락이 가장 유력한 해석")
          : (en ? L"loader stall (meshes, animations, physics or precaching)" : L"로딩 정지(메시·애니메이션·물리·프리캐시)");
        Require(Contains(noCandidates.summary_sentence, explanation), "the stall explanation is retained");
      }

      const auto buildScan = [&](std::initializer_list<ScanHit> hits) {
        auto r = noCandidates;
        for (const auto& hit : hits) {
          SuspectItem suspect{};
          suspect.module_filename = hit.file;
          suspect.score = hit.score;
          suspect.confidence_level = i18n::ConfidenceLevel::kMedium;
          suspect.confidence = i18n::ConfidenceText(lang, suspect.confidence_level);
          if (hit.file == second.file) {
            suspect.inferred_mod_name = L"Second Mod";
          }
          r.suspects.push_back(suspect);
        }
        BuildEvidenceAndSummary(r, lang);
        return r;
      };
      const auto checkNoCandidate = [&](std::initializer_list<ScanHit> hits) {
        const auto r = buildScan(hits);
        const auto& hidden = r.quick_answer;
        Require(hidden.kind == noCandidates.quick_answer.kind && hidden.case_id == "none" && hidden.likelihood == "none" &&
                  hidden.suspect_file.empty() && hidden.suspect_mod.empty() && Contains(hidden.headline, noMod),
          "filtered scan modules give no freeze lead");
        Require(r.actionable_candidates.empty(), "filtered scan modules are not actionable");
        Require(r.summary_sentence == noCandidates.summary_sentence,
          "filtered scan modules add no candidate sentence");
        const auto evidence = std::find_if(r.evidence.begin(), r.evidence.end(), [&](const auto& item) {
          return item.title == noCandidateEvidenceTitle;
        });
        Require(evidence != r.evidence.end() && evidence->confidence_level == i18n::ConfidenceLevel::kLow,
          "the detail lists scan modules as observations at Low");
        for (const auto& hit : hits) {
          Require(!Contains(hidden.headline, hit.file) && !Contains(hidden.action, hit.file),
            "the quick answer leaves filtered scan modules unnamed");
          Require(Contains(evidence->details, hit.file), "observed modules remain in the scan details");
        }
      };
      const auto checkSecondCandidate = [&](std::initializer_list<ScanHit> hits) {
        const auto r = buildScan(hits);
        const auto& scan = r.quick_answer;
        Require(scan.suspect_file == second.file && scan.suspect_mod == L"Second Mod" &&
                  scan.likelihood == "low" && Contains(scan.why_not_certain, nearby),
          "the next candidate is a nearby clue at Low");
        Require(!r.actionable_candidates.empty() && r.actionable_candidates.front().module_filename == scan.suspect_file,
          "the first actionable candidate agrees with the quick answer");
        const auto summaryClue = !explained
          ? (en ? L"Main-thread pointer scan found Second Mod (Second.dll) nearby"
                : L"메인 스레드 포인터 스캔에서 Second Mod (Second.dll)이(가) 감지됐지만")
          : (en ? L"Stack candidate: Second Mod (Second.dll) (Low; a weak clue from the pointer scan"
                : L"스택 후보: Second Mod (Second.dll)(낮음, 정식 스택 분석은 후보를 내지 못해 포인터 스캔으로 잡은 약한 단서");
        Require(Contains(r.summary_sentence, summaryClue), "the summary names the next candidate with its inferred mod name");
        for (const auto& hit : hits) {
          if (hit.file != second.file) {
            Require(!Contains(r.summary_sentence, hit.file), "the summary omits filtered scan modules");
          }
        }
        if (!explained) {
          Require(Contains(r.summary_sentence, en ? L"(Confidence: Low)" : L"(신뢰도: 낮음)"),
            "the general pointer-scan summary is Low");
        }
        const auto evidence = std::find_if(r.evidence.begin(), r.evidence.end(), [&](const auto& item) {
          return item.title == scanEvidenceTitle;
        });
        Require(evidence != r.evidence.end() && evidence->details.starts_with(L"Second Mod (Second.dll)"),
          "the stack-scan evidence lists the actionable suspect first");
      };
      for (const auto& passive : { skse, crashLogger, usvfs }) {
        checkNoCandidate({ passive });
        checkSecondCandidate({ passive, second });
      }
      checkNoCandidate({ skse, hdt });
      checkSecondCandidate({ skse, crashLogger, usvfs, second });
      checkSecondCandidate({ skse, hdt, second });

      const auto topHook = buildScan({ hdt, second });
      Require(topHook.quick_answer.suspect_file == hdt.file && topHook.quick_answer.likelihood == "low" &&
                Contains(topHook.quick_answer.why_not_certain, nearby) && Contains(topHook.summary_sentence, hdt.file) &&
                !topHook.actionable_candidates.empty() && topHook.actionable_candidates.front().module_filename == hdt.file,
        "a non-passive hook at the original top stays a nearby clue at Low");
    }
  }
}

void TestFreezeScanEvidenceWhenCrashAndHangSignalsOverlap()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261205_001224_509.dmp";
    r.exc_code = 0xC0000005u;
    r.suspects_from_stackwalk = false;
    SuspectItem suspect{};
    suspect.module_filename = L"skse64_1_6_1170.dll";
    suspect.score = 1u;
    r.suspects.push_back(suspect);

    BuildEvidenceAndSummary(r, lang);
    Require(r.is_crash_like && r.is_hang_like && r.fault_module_filename.empty(),
      "an exception during a hang capture supplies both signals without a fault module");
    Require(r.quick_answer.kind == "freeze" && r.quick_answer.case_id == "none" && r.quick_answer.suspect_file.empty(),
      "the quick answer follows the freeze path and gives no lead");
    const auto title = en ? L"Modules the stack scan saw (not cause candidates)" : L"스택 스캔에서 본 모듈(원인 후보 아님)";
    const auto evidence = std::find_if(r.evidence.begin(), r.evidence.end(), [&](const auto& item) {
      return item.title == title;
    });
    Require(evidence != r.evidence.end() && evidence->confidence_level == i18n::ConfidenceLevel::kLow &&
              Contains(evidence->details, suspect.module_filename),
      "the evidence also treats the passive hook as an observation at Low");
  }
}

void TestSnapshotsAndCleanExit()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    auto ctx = FreezeContext(en);
    ctx.isHangLike = false;
    ctx.isSnapshotLike = true;
    ctx.isManualCapture = true;
    const auto manual = BuildQuickAnswer(r, lang, ctx);
    Require(manual.kind == "snapshot" && manual.case_id == "manual_snapshot", "a manual snapshot");
    Require(Contains(manual.action, en ? L"snapshot you took" : L"직접 찍은 스냅샷"), "you took it");
    Require(Contains(manual.action, en ? L"does not mean anything is wrong" : L"문제가 있다는 뜻은 아닙니다"),
      "nothing is wrong by itself");
    Require(manual.likelihood == "none" && manual.suspect_mod.empty(), "no suspect");

    ctx.isSnapshotLike = false;
    ctx.isManualCapture = false;
    ctx.isFilteredCleanExit = true;
    const auto clean = BuildQuickAnswer(r, lang, ctx);
    Require(clean.kind == "clean_exit" && clean.likelihood == "none", "a clean exit names nothing");
  }
}

// End to end: the evidence builder fills it, the summary JSON carries it and
// the report starts with it, before the dump path and the metadata.
void TestSummaryAndReportStartWithIt()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = CrashIn(L"ExampleMod.dll", L"Example Mod");
    r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261021_053954_072.dmp";
    BuildEvidenceAndSummary(r, lang);
    Require(!r.quick_answer.headline.empty() && r.quick_answer.kind == "crash", "built with the summary");
    const auto summaryBefore = r.summary_sentence;

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
    Require(summary.contains("quick_answer") && summary["quick_answer"].is_object(), "summary JSON field");
    // The viewer analyzes a summary again when its analyzer was older.
    Require(summary.contains("analyzer_version") && summary["analyzer_version"].is_string() &&
              summary["analyzer_version"].get<std::string>().find('.') != std::string::npos,
      "the analyzer's product version");
    // Builds of one version are told apart by it (ADR-0020).
    Require(summary.contains("analyzer_build") && summary["analyzer_build"].is_string() &&
              summary["analyzer_build"].get<std::string>().size() == 16,
      "the analyzer's build id");
    const auto& qa = summary["quick_answer"];
    for (const char* key : { "kind", "case", "suspect_mod", "suspect_file", "likelihood", "likelihood_text", "headline",
                             "action", "why_not_certain", "how_it_crashed" }) {
      Require(qa.contains(key) && qa[key].is_string(), key);
    }
    Require(qa["suspect_mod"].get<std::string>() == "Example Mod", "the mod in the JSON");
    Require(summary["summary_sentence"].get<std::string>() == WideToUtf8(summaryBefore), "summary sentence unchanged");

    const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
    std::vector<std::string> lines;
    std::istringstream in(report);
    for (std::string line; std::getline(in, line);) {
      lines.push_back(line);
    }
    Require(lines.size() > 8, "report lines");
    Require(lines[0] == (en ? "SkyrimDiag Report" : "SkyrimDiag 리포트"), "title first");
    Require(lines[1] == (en ? "Quick answer" : "빠른 답"), "the quick answer right under the title");
    Require(lines[2] == "  " + WideToUtf8(skydiag::dump_tool::QuickAnswerHeadlineLine(r.quick_answer)), "headline");
    Require(lines[3].rfind(en ? "  What to try: " : "  해볼 일: ", 0) == 0, "the action");
    Require(lines[4].rfind(en ? "  Why not certain: " : "  확실하지 않은 이유: ", 0) == 0, "the doubt line");
    Require(lines[5].empty() && lines[6] == (en ? "Details" : "자세한 분석"), "then the details divider");
    Require(lines[7].rfind(en ? "Dump: " : "덤프: ", 0) == 0, "the dump path after the quick answer");
    Require(lines[8].rfind(en ? "Summary: " : "결론: ", 0) == 0, "the summary sentence stays next");
  }

  // A manual capture found by its file name, through the whole builder.
  AnalysisResult manual{};
  manual.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261018_190409_880.dmp";
  BuildEvidenceAndSummary(manual, i18n::Language::kEnglish);
  Require(manual.quick_answer.case_id == "manual_snapshot", "manual snapshot end to end");
}

// ADR-0019, in the shape of the 2026-09-18 crash: "mov rbx, [rax+0x10]" in
// SkyrimUpscaler.dll with rax = 0 (read at 0x10). The evidence, the quick
// answer's how-it-crashed line, the summary JSON and the report say what it
// did; the lead, the doubt line, the candidates and the summary sentence do
// not change.
// ADR-0033: the 2026-11-16 OSLAroused crash with the helper's FormID lookup
// in the dump. The form shows in the evidence sentence, the report's
// instruction line, the summary JSON and how it crashed; nothing else moves.
void TestFormIdFaultInstructionOutput()
{
  using skydiag::dump_tool::DescribeFaultInstruction;
  using skydiag::dump_tool::DescribeFaultInstructionPlain;
  using skydiag::dump_tool::ExplainFaultInstruction;
  using skydiag::dump_tool::FaultRecord;
  const std::vector<std::uint8_t> code = { 0x80, 0x7A, 0x1A, 0x1A };
  FaultRecord fault{};
  fault.exception_address = 0x7FF81244A5A0ull;
  fault.access_kind = 0;
  fault.address = 0x12ED0;
  fault.has_registers = true;
  fault.registers[2] = 0x12EB6;  // rdx
  auto decoded = ExplainFaultInstruction(fault, code.data(), code.size());
  Require(decoded.verdict == "bad_pointer", "decoded");
  const std::wstring form = L"TESObjectARMO (FormID 0x00012EB6, Skyrim.esm -> MUNG_UBE Armor Patch 2.esp)";

  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto crash = [&] {
      auto r = CrashIn(L"OSLAroused.dll", L"OSL Aroused - Arousal Reborn");
      r.exc_addr = 0x7FF81244A5A0ull;
      r.exc_info = { 0, 0x12ED0 };
      r.fault_module_plus_offset = L"OSLAroused.dll+0x5a5a0";
      r.fault_instruction = decoded;
      return r;
    };
    auto plain = crash();
    auto named = crash();
    named.fault_instruction.base_value_form = form;
    const auto plainQa = BuildQuickAnswer(plain, lang, CrashContext(en, plain.fault_module_filename));
    const auto namedQa = BuildQuickAnswer(named, lang, CrashContext(en, named.fault_module_filename));
    Require(namedQa.how_it_crashed == DescribeFaultInstructionPlain(named.fault_instruction, en) &&
              namedQa.how_it_crashed != plainQa.how_it_crashed,
      "how it crashed names the FormID");
    Require(namedQa.case_id == plainQa.case_id && namedQa.likelihood == plainQa.likelihood &&
              namedQa.headline == plainQa.headline && namedQa.action == plainQa.action &&
              namedQa.suspect_mod == plainQa.suspect_mod && namedQa.why_not_certain == plainQa.why_not_certain,
      "the rest of the quick answer is unchanged");
    RequirePlainWords(namedQa, "FormID clue");

    BuildEvidenceAndSummary(plain, lang);
    BuildEvidenceAndSummary(named, lang);
    Require(named.summary_sentence == plain.summary_sentence &&
              named.actionable_candidates.size() == plain.actionable_candidates.size() &&
              named.evidence.size() == plain.evidence.size(),
      "summary, candidates and evidence count unchanged");
    const std::wstring sentence = DescribeFaultInstruction(named.fault_instruction, L"OSLAroused.dll+0x5a5a0", en);
    Require(Contains(sentence, form), "the sentence names the form");
    Require(std::any_of(named.evidence.begin(), named.evidence.end(),
              [&](const auto& e) { return e.details == sentence; }),
      "the evidence item carries it");

    const auto summary = skydiag::dump_tool::BuildSummaryJson(named, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary["fault_instruction"]["base_value_form"] == WideToUtf8(form), "summary JSON base_value_form");
    const auto plainSummary =
      skydiag::dump_tool::BuildSummaryJson(plain, std::filesystem::temp_directory_path(), L"stem", true);
    Require(!plainSummary["fault_instruction"].contains("base_value_form"), "no field without a form");
    const auto report = skydiag::dump_tool::BuildReportText(named, summary, true);
    Require(report.find(std::string(en ? "FaultInstruction: " : "예외 명령어: ") +
                        "cmp byte ptr [rdx+0x1a] (80 7A 1A 1A), read 0x12ED0, rdx=0x12EB6 -> bad_pointer" +
                        (en ? " (rdx holds the FormID of " : " (rdx 값은 이 폼의 FormID: ") + WideToUtf8(form) + ")\n") !=
              std::string::npos,
      "the report line names the form");
  }
}

// ADR-0034: the 2026-11-17 script loader crash. No mod on the crashing path
// and no stack scan, so no mod is named; the matched mechanism says what the
// game was doing, and the faulting instruction what overwrote the pointer.
void TestScriptLoaderCrashOutput()
{
  using skydiag::dump_tool::DescribeFaultInstructionPlain;
  using skydiag::dump_tool::ExplainFaultInstruction;
  using skydiag::dump_tool::FaultRecord;
  const std::vector<std::uint8_t> code = { 0xC6, 0x04, 0x03, 0x00 };
  FaultRecord fault{};
  fault.exception_address = 0x7FF69A1BE7DDull;
  fault.access_kind = 0;
  fault.address = ~0ull;
  fault.has_registers = true;
  fault.registers[0] = 0x2065726120736C6Cull;  // rax
  fault.registers[3] = 0x138Dull;              // rbx
  const auto decoded = ExplainFaultInstruction(fault, code.data(), code.size());
  Require(decoded.verdict == "noncanonical" && decoded.overwritten_text == "lls are ", "decoded with its text");

  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    skydiag::dump_tool::SignatureDatabase db;
    Require(db.LoadFromJson(std::filesystem::path(__FILE__).parent_path().parent_path() / "dump_tool" / "data" /
                            "crash_signatures.json"),
      "the bundled signatures load");
    skydiag::dump_tool::SignatureMatchInput input{};
    input.exc_code = 0xC0000005u;
    input.fault_module = L"SkyrimSE.exe";
    input.fault_offset = 0x143E7DDull;
    input.game_version = "1.6.1170.0";
    input.object_types = { L"SkyrimScript::Store", L"BSScript::CompiledScriptLoader" };
    const auto sig = db.Match(input, /*useKorean=*/!en);
    Require(sig && sig->id == "PAPYRUS_SCRIPT_LOAD" && sig->scope == "mechanism" && !sig->headline.empty(),
      "the script loader mechanism");

    const auto crash = [&] {
      AnalysisResult r{};
      r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261117_015918_048.dmp";
      r.exc_code = 0xC0000005u;
      r.exc_addr = 0x7FF69A1BE7DDull;
      r.exc_info = { 0, ~0ull };
      r.fault_module_filename = L"SkyrimSE.exe";
      r.fault_module_plus_offset = L"SkyrimSE.exe+0x143e7dd";
      r.fault_instruction = decoded;
      return r;
    };
    auto ctx = CrashContext(en, L"SkyrimSE.exe");
    ctx.isGameExe = true;

    auto r = crash();
    r.signature_match = sig;
    const auto qa = BuildQuickAnswer(r, lang, ctx);
    Require(qa.case_id == "known_mechanism" && qa.suspect_mod.empty() && qa.likelihood == "none",
      "no mod named, the mechanism leads");
    Require(qa.headline == (en ? L"The game crashed to desktop (CTD). " + sig->headline + L" The tool could not name a mod."
                               : L"게임이 튕겼습니다(CTD). " + sig->headline + L" 원인 모드는 특정하지 못했습니다."),
      "what the game was doing, and that no mod is named");
    Require(qa.action == (en ? L"If you recently added or updated mods or compiled scripts (.pex) yourself, check those "
                               L"changes first (rolling back to the previous files is fine); if you are using an "
                               L"unmodified modlist, avoid disabling mods blindly and share this report for help."
                             : L"최근에 직접 추가하거나 업데이트한 모드와 새로 컴파일한 스크립트(.pex)가 있다면 그 변경부터 "
                               L"점검하고(이전 파일로 되돌려 봐도 됩니다), 모드팩 기본 상태라면 임의로 끄지 말고 이 리포트를 "
                               L"공유해 보세요."),
      "its first recommendation, without the tag");
    Require(qa.why_not_certain == sig->why_not_certain && !qa.why_not_certain.empty(), "its own doubt line");
    Require(qa.how_it_crashed == DescribeFaultInstructionPlain(decoded, en) && Contains(qa.how_it_crashed, L"lls are "),
      "how it crashed shows the text");
    RequirePlainWords(qa, "script loader");

    // A mod the evidence names keeps the lead; the mechanism stays in the summary.
    auto named = crash();
    named.signature_match = sig;
    named.actionable_candidates.push_back(Candidate(
      "cross_validated", i18n::ConfidenceLevel::kHigh, L"ExampleMod.dll", L"Example Mod", { "crash_logger_frame" }));
    Require(BuildQuickAnswer(named, lang, ctx).case_id == "candidate", "a named mod still leads");

    // A driver error moments before the crash comes first (ADR-0029): no
    // mechanism headline next to the driver's action.
    auto gpuCtx = ctx;
    gpuCtx.gpuDriverErrorSecBeforeCrash = 5u;
    gpuCtx.gpuDriverErrorName = L"nvlddmkm";
    const auto gpuQa = BuildQuickAnswer(r, lang, gpuCtx);
    Require(gpuQa.case_id == "none" && !Contains(gpuQa.headline, sig->headline) &&
              Contains(gpuQa.action, L"nvlddmkm"),
      "the driver error leads without the mechanism headline");

    // A mechanism with no headline of its own does not take over.
    auto quiet = crash();
    auto noHeadline = *sig;
    noHeadline.headline.clear();
    quiet.signature_match = noHeadline;
    const auto quietQa = BuildQuickAnswer(quiet, lang, ctx);
    Require(quietQa.case_id == "none" && quietQa.why_not_certain.empty() &&
              Contains(quietQa.action, en ? L"Share this report when asking for help" : L"이 리포트를 함께 공유"),
      "no headline, no change");

    // The report line and summary JSON carry the text.
    BuildEvidenceAndSummary(r, lang);
    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary["fault_instruction"]["overwritten_text"] == "lls are " &&
              summary["fault_instruction"]["overwritten_text_register"] == "rax",
      "summary JSON overwritten_text");
    Require(summary["quick_answer"]["case"] == "known_mechanism", "summary JSON case");
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, true);
    Require(report.find(std::string(en ? "FaultInstruction: " : "예외 명령어: ") +
                        "mov byte ptr [rbx+rax] (C6 04 03 00), write 0xFFFFFFFFFFFFFFFF, rbx=0x138D, "
                        "rax=0x2065726120736C6C -> noncanonical" +
                        (en ? " (rax holds the text \"lls are \")\n" : " (rax 값은 글자 \"lls are \")\n")) !=
              std::string::npos,
      "the report line shows the text");
    auto plainFault = crash();
    plainFault.fault_instruction.overwritten_text.clear();
    plainFault.fault_instruction.overwritten_text_register.clear();
    const auto plainSummary =
      skydiag::dump_tool::BuildSummaryJson(plainFault, std::filesystem::temp_directory_path(), L"stem", true);
    Require(!plainSummary["fault_instruction"].contains("overwritten_text") &&
              !plainSummary["fault_instruction"].contains("overwritten_text_register"),
      "no fields without text");
  }
}

// ADR-0034: a candidate the raw stack scan alone found (with history next to
// it) was only seen near the crash in memory, and the quick answer says so,
// not that "the clues point to this mod".
void TestStackScanOnlyCandidateIsNearby()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"SkyrimSE.exe";
    r.fault_module_plus_offset = L"SkyrimSE.exe+0x143e7dd";
    r.actionable_candidates.push_back(Candidate(
      "related", i18n::ConfidenceLevel::kLow, L"AnimationQueueFix.dll", L"Animation Queue Fix",
      { "actionable_stack", "history_repeat" }));
    auto ctx = CrashContext(en, r.fault_module_filename);
    ctx.isGameExe = true;
    const auto scan = BuildQuickAnswer(r, lang, ctx);
    Require(scan.suspect_mod == L"Animation Queue Fix" && scan.likelihood == "low", "still named, weakly");
    Require(Contains(scan.why_not_certain, en ? L"only seen nearby in memory" : L"메모리 근처에서 보였을 뿐"),
      "only seen nearby");

    // The same candidate from a stack walk keeps its wording.
    auto walked = r;
    walked.suspects_from_stackwalk = true;
    Require(Contains(BuildQuickAnswer(walked, lang, ctx).why_not_certain, en ? L"another file" : L"다른 파일"),
      "a walked frame points to it");
    // So does one with a Crash Logger frame next to the scan.
    auto framed = r;
    framed.actionable_candidates[0].supporting_families.push_back("crash_logger_frame");
    Require(!Contains(BuildQuickAnswer(framed, lang, ctx).why_not_certain,
              en ? L"only seen nearby in memory" : L"메모리 근처에서 보였을 뿐"),
      "a Crash Logger frame is more than a nearby slot");

    // The crash inside the scan's module: it crashed there, not only nearby.
    auto inside = CrashIn(L"ExampleMod.dll", L"Example Mod");
    inside.actionable_candidates.push_back(Candidate(
      "related", i18n::ConfidenceLevel::kLow, L"ExampleMod.dll", L"Example Mod", { "actionable_stack" }));
    const auto insideQa = BuildQuickAnswer(inside, lang, CrashContext(en, inside.fault_module_filename));
    Require(insideQa.suspect_mod == L"Example Mod" &&
              Contains(insideQa.why_not_certain, en ? L"crashed inside this mod" : L"이 모드 안에서 튕겼지만"),
      "the fault module keeps 'crashed inside'");
  }
}

void TestSystemDllStackScanSuspectIsNearby()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const bool hookFramework : { false, true }) {
      AnalysisResult r{};
      r.exc_code = 0xC0000005u;
      r.fault_module_filename = L"ucrtbase.dll";
      r.fault_module_path = L"C:\\Windows\\System32\\ucrtbase.dll";
      auto ctx = CrashContext(en, r.fault_module_filename);
      ctx.isSystem = true;

      SuspectItem s{};
      s.module_filename = hookFramework ? L"skse64_1_6_1170.dll" : L"ExampleMod.dll";
      s.confidence_level = i18n::ConfidenceLevel::kMedium;
      r.suspects.push_back(s);

      const auto scan = BuildQuickAnswer(r, lang, ctx);
      const auto likelihood = hookFramework ? "low" : "medium";
      Require(scan.suspect_file == s.module_filename && scan.likelihood == likelihood,
        "the system crash keeps its suspect and likelihood");
      Require(scan.why_not_certain == (en
          ? L"This mod was only seen nearby in memory when the game crashed, which is a weak clue."
          : L"이 모드는 게임이 튕길 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다."),
        "the system crash names the raw stack scan as a nearby clue");

      r.suspects_from_stackwalk = true;
      const auto walked = BuildQuickAnswer(r, lang, ctx);
      Require(walked.suspect_file == s.module_filename && walked.likelihood == likelihood,
        "the walked suspect has the same likelihood");
      Require(Contains(walked.why_not_certain,
          hookFramework ? (en ? L"Many mods run through this one" : L"여러 모드가 이 모드를 거쳐 동작")
                        : (en ? L"another file" : L"다른 파일")),
        "the system crash keeps the walked suspect's existing wording");
    }
  }
}

// The hook-framework and game-EXE crash branches name a raw stack-scan
// suspect as only seen nearby, like the system-DLL and generic branches.
void TestHookFrameworkAndGameExeStackScanSuspectsAreNearby()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring nearby = en
      ? L"This mod was only seen nearby in memory when the game crashed, which is a weak clue."
      : L"이 모드는 게임이 튕길 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다.";
    {
      AnalysisResult r{};
      r.exc_code = 0xC0000005u;
      r.fault_module_filename = L"po3_PapyrusExtender.dll";
      auto ctx = CrashContext(en, r.fault_module_filename);
      ctx.isHookFramework = true;
      SuspectItem s{};
      s.module_filename = L"ExampleMod.dll";
      s.confidence_level = i18n::ConfidenceLevel::kLow;
      r.suspects.push_back(s);

      const auto scan = BuildQuickAnswer(r, lang, ctx);
      Require(scan.suspect_file == s.module_filename && scan.why_not_certain == nearby,
        "a hook-framework crash names a stack-scan suspect as a nearby clue");
      r.suspects_from_stackwalk = true;
      const auto walked = BuildQuickAnswer(r, lang, ctx);
      Require(walked.suspect_file == s.module_filename && walked.why_not_certain != nearby,
        "a hook-framework crash keeps a walked suspect's wording");
    }
    {
      AnalysisResult r{};
      r.exc_code = 0xC0000005u;
      r.fault_module_filename = L"SkyrimSE.exe";
      auto ctx = CrashContext(en, r.fault_module_filename);
      ctx.isGameExe = true;
      SuspectItem s{};
      s.module_filename = L"skse64_1_6_1170.dll";
      s.confidence_level = i18n::ConfidenceLevel::kLow;
      r.suspects.push_back(s);

      const auto scan = BuildQuickAnswer(r, lang, ctx);
      Require(scan.suspect_file == s.module_filename && scan.likelihood == "low" && scan.why_not_certain == nearby,
        "a game-EXE crash names a stack-scan hook-framework suspect as a nearby clue");
      r.suspects_from_stackwalk = true;
      const auto walked = BuildQuickAnswer(r, lang, ctx);
      Require(walked.suspect_file == s.module_filename &&
          Contains(walked.why_not_certain, en ? L"Many mods run through this one" : L"여러 모드가 이 모드를 거쳐 동작"),
        "a game-EXE crash keeps the walked hook-framework wording");
    }
  }
}

void TestFaultInstructionClue()
{
  using skydiag::dump_tool::DescribeFaultInstruction;
  using skydiag::dump_tool::DescribeFaultInstructionPlain;
  using skydiag::dump_tool::ExplainFaultInstruction;
  using skydiag::dump_tool::FaultRecord;
  const std::vector<std::uint8_t> code = { 0x48, 0x8B, 0x58, 0x10, 0x48, 0x8B, 0x35 };
  const auto crash = []() {
    auto r = CrashIn(L"SkyrimUpscaler.dll", L"SkyrimUpscalerAIOBuild16-Hotfix1");
    r.exc_addr = 0x7FFA3CB46144ull;
    r.exc_info = { 0, 0x10 };
    r.fault_module_plus_offset = L"SkyrimUpscaler.dll+0x156144";
    return r;
  };
  FaultRecord fault{};
  fault.exception_address = 0x7FFA3CB46144ull;
  fault.access_kind = 0;
  fault.address = 0x10;
  fault.has_registers = true;
  fault.registers[3] = 0x7FFA3CD29780ull;  // rbx, the destination
  const auto decoded = ExplainFaultInstruction(fault, code.data(), code.size());
  Require(decoded.verdict == "null_pointer", "decoded");

  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = crash();
    const auto before = BuildQuickAnswer(r, lang, CrashContext(en, r.fault_module_filename));
    r.fault_instruction = decoded;
    const auto qa = BuildQuickAnswer(r, lang, CrashContext(en, r.fault_module_filename));
    Require(before.how_it_crashed.empty() && qa.how_it_crashed == DescribeFaultInstructionPlain(decoded, en) &&
              !qa.how_it_crashed.empty(),
      "the plain clue on its own line");
    Require(qa.case_id == before.case_id && qa.likelihood == before.likelihood && qa.headline == before.headline &&
              qa.action == before.action && qa.suspect_mod == before.suspect_mod &&
              qa.why_not_certain == before.why_not_certain,
      "the answer is otherwise unchanged");
    RequirePlainWords(qa, "fault instruction clue");

    // A likely lead has no doubt line, and still says how it crashed.
    auto likely = r;
    likely.actionable_candidates.push_back(Candidate("cross_validated", i18n::ConfidenceLevel::kHigh,
      L"SkyrimUpscaler.dll", L"SkyrimUpscalerAIOBuild16-Hotfix1", { "actionable_stack", "crash_logger_frame" }));
    const auto likelyQa = BuildQuickAnswer(likely, lang, CrashContext(en, r.fault_module_filename));
    Require(likelyQa.why_not_certain.empty() && likelyQa.how_it_crashed == qa.how_it_crashed,
      "how it crashed without a doubt line");

    auto plain = crash();
    BuildEvidenceAndSummary(plain, lang);
    BuildEvidenceAndSummary(r, lang);
    Require(r.summary_sentence == plain.summary_sentence, "summary sentence unchanged");
    Require(r.actionable_candidates.size() == plain.actionable_candidates.size(), "candidates unchanged");
    Require(r.evidence.size() == plain.evidence.size() + 1u, "one evidence item more");
    const std::wstring sentence = DescribeFaultInstruction(decoded, L"SkyrimUpscaler.dll+0x156144", en);
    Require(Contains(sentence, en ? L"(mov) tried to read 8 bytes from [rax+0x10], and rax was 0"
                                  : L"(mov)가 [rax+0x10]에서 8바이트를 읽으려 했는데 rax가 0이었습니다."),
      "the sentence");
    bool afterParameters = false;
    for (std::size_t i = 1; i < r.evidence.size(); ++i) {
      if (Contains(r.evidence[i].title, en ? L"What the faulting instruction did" : L"예외를 낸 명령어가 한 일")) {
        afterParameters = r.evidence[i].details == sentence &&
          r.evidence[i].confidence_level == i18n::ConfidenceLevel::kHigh &&
          Contains(r.evidence[i - 1].title, en ? L"Exception parameter analysis" : L"예외 파라미터 분석");
      }
    }
    Require(afterParameters, "a high evidence item right after the exception parameters");

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary.contains("fault_instruction"), "summary JSON field");
    const auto& fi = summary["fault_instruction"];
    Require(fi["verdict"] == "null_pointer" && fi["access"] == "read" && fi["address"] == "0x10" &&
              fi["mnemonic"] == "mov" && fi["operand"] == "qword ptr [rax+0x10]" && fi["bytes"] == "48 8B 58 10" &&
              fi["access_size"] == 8 && fi["address_matches"] == true && fi["effective_address"] == "0x10" &&
              fi["base_register"] == "rax" && fi["base_value"] == "0x0" && !fi.contains("index_register") &&
              !fi.contains("index_value") && !fi.contains("scale") &&
              fi["text"] == WideToUtf8(sentence),
      "summary JSON fault_instruction");
    Require(!summary.contains("fault_instruction") || !fi.contains("call_site"), "no call site for a data fault");
    Require(!plain.evidence.empty() &&
              !skydiag::dump_tool::BuildSummaryJson(plain, std::filesystem::temp_directory_path(), L"stem", true)
                 .contains("fault_instruction"),
      "no field without a decoded instruction");

    const auto report = skydiag::dump_tool::BuildReportText(r, summary, true);
    Require(report.find(std::string(en ? "FaultInstruction: " : "예외 명령어: ") +
                        "mov qword ptr [rax+0x10] (48 8B 58 10), read 0x10, rax=0x0 -> null_pointer\n") !=
              std::string::npos,
      "the report line");
    Require(report.find(std::string(en ? "  How it crashed: " : "  어떻게 튕겼나: ") +
                        WideToUtf8(DescribeFaultInstructionPlain(decoded, en)) + "\n") != std::string::npos,
      "the quick answer block's how-it-crashed line");
    Require(summary["quick_answer"]["how_it_crashed"] == WideToUtf8(DescribeFaultInstructionPlain(decoded, en)),
      "summary JSON how_it_crashed");
  }

  // Registers that do not give the address: a medium item that only states
  // the read and the address, and no quick-answer clue.
  auto unproven = crash();
  auto noRegisters = fault;
  noRegisters.has_registers = false;
  unproven.fault_instruction = ExplainFaultInstruction(noRegisters, code.data(), code.size());
  const auto before = BuildQuickAnswer(crash(), i18n::Language::kEnglish, CrashContext(true, L"SkyrimUpscaler.dll"));
  const auto unprovenQa = BuildQuickAnswer(unproven, i18n::Language::kEnglish, CrashContext(true, L"SkyrimUpscaler.dll"));
  Require(unprovenQa.why_not_certain == before.why_not_certain && unprovenQa.how_it_crashed.empty(),
    "no clue without the registers");
  BuildEvidenceAndSummary(unproven, i18n::Language::kEnglish);
  bool medium = false;
  for (const auto& e : unproven.evidence) {
    if (Contains(e.title, L"What the faulting instruction did")) {
      medium = e.confidence_level == i18n::ConfidenceLevel::kMedium &&
        e.details == L"The code at SkyrimUpscaler.dll+0x156144 tried to read memory at 0x10 and could not. An address "
                     L"this close to 0 usually means a null pointer: an object that was already gone or never created.";
    }
  }
  Require(medium, "address-only evidence");
}

// ADR-0022, in the shape of the 2026-10-26 case: Alt+F4, and 0.8 s later
// PrismaUI.dll's present hook called a freed hook trampoline. The player reads
// that this was the forced close, not a CTD, and that there is nothing to do;
// the analysis below stays for mod authors. Never called a CTD.
// ADR-0025: a save that keeps failing to load in different places.
void TestDamagedSave()
{
  using skydiag::dump_tool::EventRow;
  namespace internal = skydiag::dump_tool::internal;
  constexpr wchar_t kSave[] = L"Save76_FC70D793_0_646F7";

  // From the blackbox: the newest SaveLoadStart with no SaveLoadEnd after it.
  {
    // The plugin's own payload (SkyrimDiagSaveLoad.h).
    const auto start = [](double t, std::string_view name) {
      EventRow e{};
      e.t_ms = t;
      e.type = static_cast<std::uint16_t>(skydiag::EventType::kSaveLoadStart);
      const auto payload = skydiag::MakeSaveLoadStartPayload(name);
      e.a = payload.a;
      e.b = payload.b;
      e.c = payload.c;
      e.d = payload.d;
      return e;
    };
    const auto at = [](double t, skydiag::EventType type, std::uint64_t a = 0) {
      EventRow e{};
      e.t_ms = t;
      e.type = static_cast<std::uint16_t>(type);
      e.a = a;
      return e;
    };
    const std::string_view name76 = "Save76_FC70D793_0_646F726F_Tamriel_000843_20261101071101_14_1";
    const std::string_view name75 = "Save75_FC70D793_0_646F726F_Tamriel_000839_20261101064910_14_1";
    auto info = internal::DetectSaveLoad({ at(1000.0, skydiag::EventType::kHeartbeat), start(240100.0, name76),
      at(259600.0, skydiag::EventType::kCrash, 0xC0000005u) });
    char key[17]{};
    std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(skydiag::SaveNameKey(name76)));
    Require(info.seen && info.in_progress && info.name == kSave && info.key == key && info.timed_to_crash &&
              info.seconds_loading > 19.49 && info.seconds_loading < 19.51,
      "a crash while loading a save");
    // A freeze has no Crash event: the newest event is all there is.
    info = internal::DetectSaveLoad({ start(1000.0, name76), at(41000.0, skydiag::EventType::kHeartbeat) });
    Require(info.in_progress && !info.timed_to_crash && info.seconds_loading == 40.0, "a load with no crash");
    // A new game leaves no save in play.
    info = internal::DetectSaveLoad({ start(1000.0, name76), at(9000.0, skydiag::EventType::kSaveLoadEnd, 1),
      at(20000.0, skydiag::EventType::kSaveLoadEnd, 2), at(60000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(!info.seen && !info.in_progress && info.name.empty() && info.key.empty(), "a new game after a load");
    // No name: no key, so unnamed loads never match each other.
    info = internal::DetectSaveLoad({ start(1000.0, ""), at(2000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.seen && info.in_progress && info.key.empty(), "a load with no name");
    // A UTF-8 name is read as UTF-8 and cut before a character it would split
    // (seven 3-byte letters fit in 23 bytes; /utf-8 makes this literal UTF-8).
    info = internal::DetectSaveLoad(
      { start(1000.0, "한글세이브이름입니다"), at(2000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.name == L"한글세이브이름", "a UTF-8 save name");
    info = internal::DetectSaveLoad({ start(1000.0, name75), at(9000.0, skydiag::EventType::kSaveLoadEnd, 1),
      at(60000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.seen && !info.in_progress && info.seconds_loading == 0.0 && info.name == L"Save75_FC70D793_0_646F7",
      "a crash after the load finished");
    info = internal::DetectSaveLoad({ start(1000.0, name75), at(9000.0, skydiag::EventType::kSaveLoadEnd, 1),
      start(20000.0, name76), at(25000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.in_progress && info.name == kSave, "the newest load counts");
    // ADR-0025 (2026-11-06): another save this session loaded, newest first.
    Require(info.other_loaded_name == L"Save75_FC70D793_0_646F7" && info.other_loaded_this_session &&
              info.other_loaded_unix == 0u,
      "another save this session loaded");
    info = internal::DetectSaveLoad({ start(1000.0, name75), at(9000.0, skydiag::EventType::kSaveLoadEnd, 1),
      start(10000.0, name76), at(15000.0, skydiag::EventType::kSaveLoadEnd, 1), start(20000.0, name76),
      at(25000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.in_progress && info.other_loaded_name == L"Save75_FC70D793_0_646F7",
      "the same save loading before is not another save");
    info = internal::DetectSaveLoad({ start(1000.0, name75), at(9000.0, skydiag::EventType::kSaveLoadEnd, 0),
      start(20000.0, name76), at(25000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.in_progress && info.other_loaded_name.empty() && !info.other_loaded_this_session,
      "a failed load of another save is no load");
    info = internal::DetectSaveLoad({ start(1000.0, name75), at(9000.0, skydiag::EventType::kSaveLoadEnd, 1),
      start(20000.0, ""), at(25000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(info.in_progress && info.other_loaded_name.empty(), "an unnamed load cannot tell another save");
    info = internal::DetectSaveLoad({ start(1000.0, name75), at(9000.0, skydiag::EventType::kSaveLoadEnd, 1),
      at(60000.0, skydiag::EventType::kCrash, 0xC0000005u) });
    Require(!info.in_progress && info.other_loaded_name.empty(), "only a load in progress asks");
    Require(!internal::DetectSaveLoad({ at(1000.0, skydiag::EventType::kCrash, 0xC0000005u) }).seen, "no load seen");

    Require(internal::EventTypeName(start(0.0, name76).type) == L"SaveLoadStart" &&
              internal::EventTypeName(static_cast<std::uint16_t>(skydiag::EventType::kSaveLoadEnd)) == L"SaveLoadEnd",
      "the events' names");
    const auto e = start(0.0, name76);
    Require(internal::FormatEventDetail(e.type, e.a, e.b, e.c, e.d) == std::wstring(L"save=") + kSave &&
              internal::FormatEventDetail(static_cast<std::uint16_t>(skydiag::EventType::kSaveLoadEnd), 1, 0, 0, 0) ==
                L"loaded" &&
              internal::FormatEventDetail(static_cast<std::uint16_t>(skydiag::EventType::kSaveLoadEnd), 0, 0, 0, 0) ==
                L"failed" &&
              internal::FormatEventDetail(static_cast<std::uint16_t>(skydiag::EventType::kSaveLoadEnd), 2, 0, 0, 0) ==
                L"new_game",
      "the events' details");
  }

  const auto crash = [&](std::size_t earlier, std::size_t places, std::size_t otherSaves) {
    auto r = CrashIn(L"LocationalEncounterZones.dll", L"Locational Encounter Zones");
    r.suspects.push_back(SuspectItem{});
    r.suspects.back().module_filename = L"LocationalEncounterZones.dll";
    r.suspects.back().confidence_level = i18n::ConfidenceLevel::kMedium;
    r.state_flags = skydiag::kState_Loading;
    r.save_load.seen = true;
    r.save_load.in_progress = true;
    r.save_load.name = kSave;
    r.save_load.key = "0123456789abcdef";
    r.save_load.seconds_loading = 19.4;
    r.save_load.timed_to_crash = true;
    r.save_load.earlier_crashes = earlier;
    r.save_load.crash_places = places;
    r.save_load.other_save_crashes = otherSaves;
    return r;
  };
  const auto saveLine = [](const AnalysisResult& r, std::wstring_view tag) {
    for (std::size_t i = 0; i < r.recommendations.size(); ++i) {
      if (r.recommendations[i].rfind(tag, 0) == 0) {
        return i;
      }
    }
    return r.recommendations.size();
  };
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring damagedTag = en ? L"[Damaged save] " : L"[세이브 손상] ";
    const std::wstring saveTag = en ? L"[Save] " : L"[세이브] ";

    // Two failed loads of one save, in two places: the save leads.
    auto plain = crash(0, 0, 0);
    plain.save_load = {};
    BuildEvidenceAndSummary(plain, lang);
    auto r = crash(1, 2, 0);
    BuildEvidenceAndSummary(r, lang);
    const auto& qa = r.quick_answer;
    const std::wstring lead = en
      ? std::wstring(L"Loading the same save (") + kSave + L") has crashed or frozen 2 times so far, in 2 different "
          L"places. The save's data may be damaged; one mod is less likely."
      : std::wstring(L"같은 세이브(") + kSave + L")를 불러오다 이번까지 2번 튕기거나 멈췄고, 난 곳이 2곳으로 서로 "
          L"달랐습니다. 모드 하나의 문제보다 이 세이브의 데이터가 깨졌을 가능성이 있습니다.";
    Require(qa.kind == "crash" && qa.case_id == "damaged_save" && qa.likelihood == "medium" && qa.suspect_mod.empty(),
      "the damaged save leads");
    Require(qa.headline == (en ? L"The game crashed to desktop (CTD). " : L"게임이 튕겼습니다(CTD). ") + lead,
      "the damaged-save headline");
    Require(Contains(qa.action, en ? L"Load a save made before this one." : L"이 세이브보다 먼저 만든 세이브를 불러와 보세요.") &&
              Contains(qa.action, en ? L"check whether the problem comes back only with the save that failed"
                                     : L"문제가 난 세이브에서만 반복되는지 확인해 보세요") &&
              !Contains(qa.action, en ? L"this save only" : L"이 세이브만의 문제"),
      "load an earlier save, and see whether only this one fails");
    Require(!qa.why_not_certain.empty(), "why it is not certain");
    RequirePlainWords(qa, "damaged save");
    Require(r.summary_sentence == lead + L" " + plain.summary_sentence, "summary prefix");
    Require(!r.recommendations.empty() && r.recommendations[0].rfind(damagedTag, 0) == 0 &&
              skydiag::dump_tool::SelectNextActionIndex(r.recommendations) == 0u,
      "the damaged-save line is the next action");
    Require(saveLine(r, saveTag) == r.recommendations.size(), "no one-off save line beside it");
    bool evidence = false;
    for (const auto& item : r.evidence) {
      if (item.title == (en ? L"Captured while a save was loading" : L"캡처 당시 세이브를 불러오는 중")) {
        evidence = item.confidence_level == i18n::ConfidenceLevel::kMedium &&
                   Contains(item.details, en ? L"19.4 s after its load started" : L"19.4초 뒤") &&
                   Contains(item.details, en ? L"Earlier failed loads of the same save: 1 (in 2 places with this one)."
                                             : L"같은 세이브를 불러오다 난 이전 사고: 1번(이번까지 난 곳 2곳).");
      }
    }
    Require(evidence, "the save-load evidence item");

    Require(!skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true)["save_load"]
               .contains("history_fingerprint"),
      "no fingerprint when no history was read");
    r.save_load.history_fingerprint = "9509785e8fa8add1";
    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary["save_load"]["history_fingerprint"] == "9509785e8fa8add1",
      "the history the judgement read, for the viewer to tell it is stale");
    Require(summary["save_load"]["name"] == WideToUtf8(kSave) && summary["save_load"]["in_progress"] == true &&
              summary["save_load"]["seconds_loading"] == 19.4 && summary["save_load"]["earlier_failed_loads"] == 1 &&
              summary["save_load"]["failed_load_places"] == 2 && summary["save_load"]["other_save_failed_loads"] == 0 &&
              summary["save_load"]["damaged_save_suspected"] == true && summary["quick_answer"]["case"] == "damaged_save",
      "summary JSON save_load");
    Require(!skydiag::dump_tool::BuildSummaryJson(plain, std::filesystem::temp_directory_path(), L"stem", true)
               .contains("save_load"),
      "no field without a save load");
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, true);
    Require(report.find(en ? "Save: Save76_FC70D793_0_646F7 (loading, 19.4 s in; earlier failed loads 1, places 2)\n"
                           : "세이브: Save76_FC70D793_0_646F7 (불러오는 중, 19.4초째; 이전에 불러오다 난 사고 1번, 난 곳 2곳)\n") !=
              std::string::npos,
      "the report's save line");

    // The same place again may be one mod's bug with this save: the mod leads.
    auto samePlace = crash(1, 1, 0);
    BuildEvidenceAndSummary(samePlace, lang);
    Require(samePlace.quick_answer.case_id == plain.quick_answer.case_id &&
              samePlace.summary_sentence == plain.summary_sentence,
      "same place: the analysis leads");
    const auto once = saveLine(samePlace, saveTag);
    Require(once < samePlace.recommendations.size() && saveLine(samePlace, damagedTag) == samePlace.recommendations.size() &&
              Contains(samePlace.recommendations[once],
                en ? L"Loading this save (Save76_FC70D793_0_646F7) has crashed or frozen 2 times so far, in the same "
                     L"place each time"
                   : L"세이브(Save76_FC70D793_0_646F7)를 불러오다 이번까지 2번 튕기거나 멈췄습니다. 매번 같은 곳이라") &&
              skydiag::dump_tool::SelectNextActionIndex(samePlace.recommendations) != once,
      "same place: a save line, not the next action");

    auto unknownPlace = crash(1, 1, 0);
    unknownPlace.save_load.all_places_known = false;
    BuildEvidenceAndSummary(unknownPlace, lang);
    const auto advice = saveLine(unknownPlace, saveTag);
    Require(unknownPlace.quick_answer.case_id == plain.quick_answer.case_id &&
              advice < unknownPlace.recommendations.size() &&
              !Contains(unknownPlace.recommendations[advice], en ? L"same place" : L"매번 같은 곳"),
      "An earlier load with no recorded location proves neither the same place nor a different one");

    // The first failed load of a save: what would tell.
    auto first = crash(0, 0, 0);
    BuildEvidenceAndSummary(first, lang);
    const auto firstLine = saveLine(first, saveTag);
    Require(first.quick_answer.case_id == plain.quick_answer.case_id && firstLine < first.recommendations.size() &&
              Contains(first.recommendations[firstLine],
                en ? L"crashed while loading a save (Save76_FC70D793_0_646F7). If loading it fails again"
                   : L"세이브(Save76_FC70D793_0_646F7)를 불러오다 튕겼습니다. 같은 세이브에서 또 그러면"),
      "the first failed load");

    // ADR-0025 (2026-11-06): another save that loaded, told right after what
    // happened and before the advice.
    {
      Require(r.quick_answer.why_not_certain ==
                (en ? L"There is no record of another save loading fine, so whether only this save fails is not known."
                    : L"다른 세이브를 정상적으로 불러온 기록이 없어서, 이 세이브에서만 실패하는지는 알 수 없습니다."),
        "damaged save with no other load known");
      auto withOther = crash(0, 0, 0);
      withOther.save_load.other_loaded_name = L"Save75_FC70D793_0_646F7";
      withOther.save_load.other_loaded_this_session = true;
      BuildEvidenceAndSummary(withOther, lang);
      const std::wstring sessionSentence = en
        ? L"Another save (Save75_FC70D793_0_646F7) loaded fine earlier in this game session."
        : L"이번 게임에서 먼저 불러온 다른 세이브(Save75_FC70D793_0_646F7)는 정상적으로 열렸습니다.";
      const auto otherLine = saveLine(withOther, saveTag);
      Require(otherLine < withOther.recommendations.size() &&
                Contains(withOther.recommendations[otherLine],
                  (en ? L"while loading a save (Save76_FC70D793_0_646F7). " : L"튕겼습니다. ") + sessionSentence +
                    (en ? L" If loading it fails again" : L" 같은 세이브에서 또 그러면")),
        "the save line tells another save loaded");
      bool told = false;
      for (const auto& item : withOther.evidence) {
        told = told || Contains(item.details, sessionSentence);
      }
      Require(told, "the evidence item tells it too");
      const auto otherSummary =
        skydiag::dump_tool::BuildSummaryJson(withOther, std::filesystem::temp_directory_path(), L"stem", true);
      Require(otherSummary["save_load"]["other_save_loaded"]["name"] == "Save75_FC70D793_0_646F7" &&
                otherSummary["save_load"]["other_save_loaded"]["this_session"] == true &&
                otherSummary["save_load"]["other_save_loaded"]["loaded_unix"] == 0 &&
                !skydiag::dump_tool::BuildSummaryJson(first, std::filesystem::temp_directory_path(), L"stem", true)
                   ["save_load"].contains("other_save_loaded"),
        "summary JSON other_save_loaded");
      Require(skydiag::dump_tool::BuildReportText(withOther, otherSummary, true)
                  .find(en ? "(loading, 19.4 s in; another save loaded: Save75_FC70D793_0_646F7)"
                           : "(불러오는 중, 19.4초째; 정상적으로 열린 다른 세이브: Save75_FC70D793_0_646F7)") !=
                std::string::npos,
        "the report's save line names it");

      // Recorded by the helper in an earlier session: when, in local time.
      auto damagedOther = crash(1, 2, 0);
      damagedOther.save_load.other_loaded_name = L"Save75_FC70D793_0_646F7";
      damagedOther.save_load.other_loaded_unix = 1793520300u;
      BuildEvidenceAndSummary(damagedOther, lang);
      const auto seconds = static_cast<std::time_t>(1793520300);
      std::tm local{};
      wchar_t when[32]{};
      Require(localtime_s(&local, &seconds) == 0 && std::wcsftime(when, 32, L"%m/%d %H:%M", &local) > 0u, "local time");
      Require(damagedOther.quick_answer.case_id == "damaged_save" &&
                damagedOther.quick_answer.why_not_certain ==
                  (en ? (std::wstring(L"Another save (Save75_FC70D793_0_646F7) loaded fine at ") + when +
                          L". A mod may still fail only on this save's data, so it is not certain.")
                      : (std::wstring(L"다른 세이브(Save75_FC70D793_0_646F7)는 ") + when +
                          L"에 정상적으로 열렸습니다. 그래도 어떤 모드가 이 세이브의 데이터에서만 실패하는 것일 수 있어 단정할 수는 없습니다.")),
        "a damaged save tells when another save loaded");
    }

    // A capture with no Crash event says when the last record was, not the crash.
    auto stuck = crash(0, 0, 0);
    stuck.save_load.timed_to_crash = false;
    BuildEvidenceAndSummary(stuck, lang);
    bool lastRecord = false;
    for (const auto& item : stuck.evidence) {
      lastRecord = lastRecord || Contains(item.details, en ? L"the last record is 19.4 s after its load started"
                                                           : L"마지막 기록은 불러오기를 시작한 지 19.4초 뒤입니다");
    }
    const auto stuckSummary =
      skydiag::dump_tool::BuildSummaryJson(stuck, std::filesystem::temp_directory_path(), L"stem", true);
    Require(lastRecord && stuckSummary["save_load"]["timed_to_crash"] == false &&
              skydiag::dump_tool::BuildReportText(stuck, stuckSummary, true)
                  .find(en ? "(loading, last record 19.4 s in)" : "(불러오는 중, 마지막 기록 19.4초째)") != std::string::npos,
      "no Crash event: the last record");

    // Which captures count as a failed load in the crash history.
    {
      namespace internal = skydiag::dump_tool::internal;
      auto counted = crash(0, 0, 0);
      counted.is_crash_like = true;
      Require(internal::CountsAsFailedLoad(counted), "a crash while loading counts");
      auto autoFreeze = crash(0, 0, 0);
      autoFreeze.is_hang_like = true;
      Require(internal::CountsAsFailedLoad(autoFreeze), "an automatic freeze capture counts");
      auto manual = autoFreeze;
      manual.is_manual_capture = true;
      Require(!internal::CountsAsFailedLoad(manual), "a manual capture does not");
      auto snapshot = crash(0, 0, 0);
      snapshot.is_snapshot_like = true;
      Require(!internal::CountsAsFailedLoad(snapshot), "a snapshot does not");
      auto closing = counted;
      closing.forced_close.detected = true;
      Require(!internal::CountsAsFailedLoad(closing), "a forced close does not");
      auto unnamed = counted;
      unnamed.save_load.key.clear();
      Require(!internal::CountsAsFailedLoad(unnamed), "a load with no name does not");
      auto finished = counted;
      finished.save_load.in_progress = false;
      Require(!internal::CountsAsFailedLoad(finished), "a finished load does not");
    }

    // Where a failed load failed: the faulting module and offset, else what the
    // faulting instruction did; not the crash bucket, which holds the callers.
    {
      namespace internal = skydiag::dump_tool::internal;
      auto inModule = crash(0, 0, 0);
      inModule.fault_module_filename = L"SkyrimSE.exe";
      inModule.fault_module_offset = 0x172a1e;
      inModule.crash_bucket_key = L"CTD3-7dbaf39d10226dde";
      auto otherCaller = inModule;
      otherCaller.crash_bucket_key = L"CTD3-0000000000000001";
      Require(internal::SaveLoadFailurePlace(inModule) == "0xc0000005|skyrimse.exe+0x172a1e" &&
                internal::SaveLoadFailurePlace(otherCaller) == internal::SaveLoadFailurePlace(inModule),
        "one fault from two call paths is one place");
      auto noModule = crash(0, 0, 0);
      noModule.fault_module_filename.clear();
      noModule.fault_instruction = {};
      Require(internal::SaveLoadFailurePlace(noModule).empty(), "an exception code alone has no known place");
      noModule.fault_instruction.verdict = "bad_jump";
      noModule.fault_instruction.access = "execute";
      noModule.fault_instruction.target_state = "not_executable";
      Require(internal::SaveLoadFailurePlace(noModule) == "0xc0000005|bad_jump|execute|not_executable",
        "a jump into data has a place without a module");
      auto freeze = crash(0, 0, 0);
      freeze.exc_code = 0;
      freeze.crash_bucket_key = L"HANG1-a29167f39cb6f9b0";
      Require(internal::SaveLoadFailurePlace(freeze) == "freeze|HANG1-a29167f39cb6f9b0", "a freeze's place");
      freeze.crash_bucket_key.clear();
      Require(internal::SaveLoadFailurePlace(freeze).empty(), "a freeze without a bucket has no known place");
    }

    // A known cause with its own fix leads everywhere: the quick answer, the
    // next action and the summary sentence.
    {
      auto known = crash(1, 2, 0);
      skydiag::dump_tool::SignatureMatch sig{};
      sig.id = "CONTENT_CATALOG_FORMAT_MISMATCH";
      sig.scope = "root_cause";
      sig.confidence_level = i18n::ConfidenceLevel::kMedium;
      sig.recommendations.push_back(en ? L"[Known cause] Move ContentCatalog.txt to the Recycle Bin."
                                       : L"[알려진 원인] ContentCatalog.txt를 휴지통으로 옮기세요.");
      known.signature_match = sig;
      BuildEvidenceAndSummary(known, lang);
      Require(known.quick_answer.case_id == "known_issue" &&
                !Contains(known.summary_sentence, en ? L"Loading the same save" : L"같은 세이브(") &&
                saveLine(known, damagedTag) == known.recommendations.size(),
        "a known cause leads, not the save");
    }

    // Other saves failed too: the mod setup, not one save.
    auto otherSaves = crash(1, 2, 1);
    BuildEvidenceAndSummary(otherSaves, lang);
    const auto setup = saveLine(otherSaves, saveTag);
    Require(otherSaves.quick_answer.case_id != "damaged_save" && setup < otherSaves.recommendations.size() &&
              Contains(otherSaves.recommendations[setup], en ? L"the mod setup is more likely" : L"모드 구성 쪽일 가능성이 큽니다"),
      "other saves failed too");

    // A load that finished before the crash says nothing about the save.
    auto loaded = crash(1, 2, 0);
    loaded.save_load.in_progress = false;
    BuildEvidenceAndSummary(loaded, lang);
    Require(loaded.quick_answer.case_id != "damaged_save" && saveLine(loaded, saveTag) == loaded.recommendations.size(),
      "a finished load");
    const auto loadedSummary =
      skydiag::dump_tool::BuildSummaryJson(loaded, std::filesystem::temp_directory_path(), L"stem", true);
    Require(skydiag::dump_tool::BuildReportText(loaded, loadedSummary, true)
                .find(en ? "Save: Save76_FC70D793_0_646F7 (loaded before the capture)\n"
                         : "세이브: Save76_FC70D793_0_646F7 (캡처 전에 불러오기 끝남)\n") != std::string::npos,
      "the report's finished-load line");

    // A forced close stays a forced close.
    auto closing = crash(1, 2, 0);
    closing.forced_close.detected = true;
    closing.forced_close.kind = "alt_f4";
    BuildEvidenceAndSummary(closing, lang);
    Require(closing.quick_answer.case_id == "forced_close" && saveLine(closing, damagedTag) == closing.recommendations.size() &&
              saveLine(closing, saveTag) == closing.recommendations.size(),
      "a forced close");
  }
}

// The summary, the checklist and the share text name a candidate's signal
// families with one set of words.
void TestCandidateFamilyLabels()
{
  namespace internal = skydiag::dump_tool::internal;
  skydiag::dump_tool::ActionableCandidate candidate{};
  candidate.supporting_families = { "crash_logger_frame", "history_repeat", "actionable_stack", "resource_provider" };
  Require(internal::JoinCandidateFamilies(candidate, false) ==
            L"Crash Logger 프레임 + 반복 이력 + 스택 분석 + 근처 리소스 제공 모드",
    "Korean family labels");
  Require(internal::JoinCandidateFamilies(candidate, true) ==
            L"Crash Logger frame + history repeat + actionable stack + near resource provider",
    "English family labels");
  Require(internal::CandidateHasFamily(candidate, "history_repeat") &&
            !internal::CandidateHasFamily(candidate, "hang_thread_group"),
    "family lookup");
  Require(internal::DescribeCandidateFamily("not_a_family", false) == L"기타 신호", "an unknown family");
  candidate.supporting_families.clear();
  Require(internal::JoinCandidateFamilies(candidate, false) == L"제한된 근거", "no family");
}

// Batch D: what a player reads first in the text report, and no noise in it.
struct GpuDriverLogFixture
{
  std::string json = R"({"version":1,"since_unix":1000,"until_unix":2000,"total":3,"events":[
    {"provider":"nvlddmkm","id":153,"level":2,"unix":1500,"message":"Error occurred on GPUID: 100"},
    {"provider":"nvlddmkm","id":153,"level":2,"unix":1700,"message":"Error occurred on GPUID: 100"},
    {"provider":"Display","id":4101,"level":3,"unix":1900,
     "message":"디스플레이 드라이버 nvlddmkm이(가) 응답을 멈추었으며 복구되었습니다."}]})";
};

// ADR-0026: the display drivers' events the helper put in a freeze capture.
void TestGpuDriverLog()
{
  namespace dt = skydiag::dump_tool;
  GpuDriverLogFixture fixture;
  dt::GpuDriverLog log{};
  Require(!dt::ApplyGpuDriverLogJson("{ damaged", log) && !log.recorded, "a damaged stream is ignored");
  Require(!dt::ApplyGpuDriverLogJson(R"({"version":2,"events":[]})", log) && !log.recorded, "another version");
  Require(dt::ApplyGpuDriverLogJson(fixture.json, log) && log.recorded && log.total == 3u && log.events.size() == 3u &&
            log.events[0].provider == L"nvlddmkm" && log.events[2].id == 4101u && dt::GpuDriverProblemCount(log) == 3u,
    "the helper's stream is read");
  Require(dt::DescribeGpuDriverLog(log, 2000u, false) ==
              L"게임 시작 이후 3건: Display 4101 1번(디스플레이 드라이버 nvlddmkm이(가) 응답을 멈추었으며 복구되었습니다.), "
              L"nvlddmkm 153 2번(Error occurred on GPUID: 100), 마지막은 캡처 100초 전" &&
            dt::DescribeGpuDriverLog(log, 2000u, true) ==
              L"3 since the game started: Display 4101 x1 (디스플레이 드라이버 nvlddmkm이(가) 응답을 멈추었으며 "
              L"복구되었습니다.), nvlddmkm 153 x2 (Error occurred on GPUID: 100), the last 100 s before the capture",
    "grouped by driver and event, the newest first");
  dt::GpuDriverLog none{};
  Require(dt::ApplyGpuDriverLogJson(R"({"version":1,"since_unix":10,"until_unix":20,"total":0,"events":[]})", none) &&
            dt::DescribeGpuDriverLog(none, 20u, false) == L"게임 시작 이후 없음" &&
            dt::DescribeGpuDriverLog(dt::GpuDriverLog{}, 20u, false).empty(),
    "none, and nothing when the log was not read");
  // Counted by the helper, but no event could be kept: the last-event time
  // used to be read from the empty list, and GpuDriverProblemCount must still
  // report the counted total rather than 0.
  dt::GpuDriverLog countedOnly{};
  Require(dt::ApplyGpuDriverLogJson(R"({"version":1,"since_unix":10,"until_unix":20,"total":2,"events":[]})", countedOnly) &&
            dt::GpuDriverProblemCount(countedOnly) == 2u &&
            dt::DescribeGpuDriverLog(countedOnly, 20u, true) ==
              L"2 since the game started (their details could not be read)" &&
            dt::DescribeGpuDriverLog(countedOnly, 20u, false) == L"게임 시작 이후 2건 (내용은 읽지 못함)",
    "a count without events is told as that");

  // When a post-capture event is also present (unix > captureUnix), the "last
  // before the capture" time still comes from the newest problem <= captureUnix.
  dt::GpuDriverLog withLater{};
  Require(dt::ApplyGpuDriverLogJson(R"({"version":1,"since_unix":1000,"until_unix":2500,"total":2,"events":[
    {"provider":"nvlddmkm","id":153,"level":2,"unix":1900,"message":"Error occurred on GPUID: 100"},
    {"provider":"nvlddmkm","id":153,"level":2,"unix":2200,"message":"Error occurred on GPUID: 100"}]})", withLater) &&
            Contains(dt::DescribeGpuDriverLog(withLater, 2000u, true), L", the last 100 s before the capture") &&
            Contains(dt::DescribeGpuDriverLog(withLater, 2000u, false), L", 마지막은 캡처 100초 전"),
    "post-capture GPU event must not hide the last pre-capture problem time");

  // An information event (from a stream that kept them) is neither counted,
  // grouped nor the last one: the error was 1 h 40 min before the capture.
  dt::GpuDriverLog mixed{};
  Require(dt::ApplyGpuDriverLogJson(R"({"version":1,"since_unix":1000,"until_unix":8000,"total":3,"events":[
    {"provider":"nvlddmkm","id":153,"level":2,"unix":2000,"message":"Error occurred on GPUID: 100"},
    {"provider":"igfx","id":1,"level":4,"unix":7900,"message":"info"},
    {"provider":"igfx","id":1,"level":4,"unix":7950,"message":"info"}]})", mixed) &&
            dt::GpuDriverProblemCount(mixed) == 1u,
    "one error among information events");
  Require(dt::DescribeGpuDriverLog(mixed, 8000u, false) ==
            L"게임 시작 이후 1건: nvlddmkm 153 1번(Error occurred on GPUID: 100), 마지막은 캡처 100분 전",
    "errors and warnings only, and the time of the last of them");

  // The helper could not read the log to the end: none found is not none.
  dt::GpuDriverLog unfinished{};
  Require(dt::ApplyGpuDriverLogJson(
            R"({"version":1,"since_unix":10,"until_unix":20,"total":0,"complete":false,"events":[]})", unfinished) &&
            !unfinished.complete && dt::DescribeGpuDriverLog(unfinished, 20u, false) == L"찾은 것 없음(기록을 끝까지 읽지 못함)" &&
            dt::DescribeGpuDriverLog(unfinished, 20u, true) == L"none found, but the log could not be read to the end",
    "an unfinished read is not none");
  Require(log.complete && Contains(dt::DescribeGpuDriverLog(log, 2000u, false), L"마지막은 캡처") &&
            !Contains(dt::DescribeGpuDriverLog(log, 2000u, false), L"끝까지"),
    "a stream without the field was read to the end");
  dt::GpuDriverLog partial = log;
  partial.complete = false;
  Require(Contains(dt::DescribeGpuDriverLog(partial, 2000u, false), L" (기록을 끝까지 읽지 못함), 마지막은 캡처 100초 전"),
    "events found before the read stopped say it stopped");

  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring tag = en ? L"[GPU driver] " : L"[GPU 드라이버] ";
    AnalysisResult hang{};
    hang.dump_path = L"C:\\out\\SkyrimDiag_Hang_20261106_170000_000.dmp";
    hang.freeze_analysis.has_analysis = true;
    hang.freeze_analysis.state_id = "freeze_candidate";
    hang.dump_capture_unix = 2000u;
    hang.gpu_driver_log = log;
    BuildEvidenceAndSummary(hang, lang);
    bool line = false;
    for (const auto& rec : hang.recommendations) {
      line = line || (rec.rfind(tag, 0) == 0 && Contains(rec, en ? L"reinstall the graphics driver" : L"그래픽 드라이버를 깨끗이 다시 설치"));
    }
    Require(hang.is_hang_like && line, "a freeze with driver errors: the GPU line");
    bool evidence = false;
    for (const auto& item : hang.evidence) {
      evidence = evidence || (item.title == (en ? L"The graphics driver logged errors while the game ran"
                                                : L"게임 중 그래픽 드라이버 오류가 기록됨") &&
                               item.confidence_level == i18n::ConfidenceLevel::kMedium &&
                               Contains(item.details, en ? L"does not make it the cause" : L"단정할 수는 없습니다"));
    }
    Require(evidence, "the evidence item");
    const auto summary = skydiag::dump_tool::BuildSummaryJson(hang, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary["gpu_driver_events"]["total"] == 3 && summary["gpu_driver_events"]["problems"] == 3 &&
              summary["gpu_driver_events"]["complete"] == true &&
              summary["gpu_driver_events"]["events"].size() == 3u &&
              summary["gpu_driver_events"]["events"][0]["message"] == "Error occurred on GPUID: 100",
      "summary JSON gpu_driver_events");
    Require(skydiag::dump_tool::BuildReportText(hang, summary, true)
                .find(en ? "GPU driver events: 3 since the game started" : "그래픽 드라이버 기록: 게임 시작 이후 3건") !=
              std::string::npos,
      "the report line");

    // Informational events only, or none: no GPU line.
    AnalysisResult quiet = hang;
    quiet.recommendations.clear();
    quiet.evidence.clear();
    quiet.gpu_driver_log = none;
    BuildEvidenceAndSummary(quiet, lang);
    bool quietLine = false;
    bool quietEvidence = false;
    for (const auto& rec : quiet.recommendations) {
      quietLine = quietLine || rec.rfind(tag, 0) == 0;
    }
    for (const auto& item : quiet.evidence) {
      quietEvidence = quietEvidence || (item.title == (en ? L"Graphics driver events while the game ran" : L"게임 중 그래픽 드라이버 기록") &&
                                        item.confidence_level == i18n::ConfidenceLevel::kLow);
    }
    Require(!quietLine && quietEvidence, "no driver errors: said, and no GPU line");

    // A crash is not told to look at the GPU from this alone.
    auto crash = CrashIn(L"SkyrimSE.exe", L"");
    crash.gpu_driver_log = log;
    BuildEvidenceAndSummary(crash, lang);
    bool crashLine = false;
    for (const auto& rec : crash.recommendations) {
      crashLine = crashLine || rec.rfind(tag, 0) == 0;
    }
    Require(!crashLine, "only a freeze gets the GPU line");

    // ADR-0029: a driver error moments before a crash is the first thing to
    // check, and the mod the crash is in stays named as the second.
    const std::wstring crashTag = en ? L"[Driver error before crash] " : L"[크래시 직전 드라이버 오류] ";
    const auto gpuLines = [&](const AnalysisResult& r) {
      std::size_t count = 0;
      for (const auto& rec : r.recommendations) {
        count += (rec.rfind(tag, 0) == 0 || rec.rfind(crashTag, 0) == 0) ? 1u : 0u;
      }
      return count;
    };
    auto soon = CrashIn(L"wheeler.dll", L"Wheeler ctd-fix");
    soon.gpu_driver_log = log;
    soon.dump_capture_unix = 1914u;  // 14 s after the Display 4101 at 1900
    BuildEvidenceAndSummary(soon, lang);
    Require(gpuLines(soon) == 1u && soon.recommendations.front().rfind(crashTag, 0) == 0 &&
              Contains(soon.recommendations.front(), en ? L"14 s before the crash" : L"튕기기 14초 전") &&
              Contains(soon.recommendations.front(), en ? L"does not prove" : L"단정할 수는"),
      "the driver line leads a crash that follows a driver error");
    Require(skydiag::dump_tool::SelectNextActionIndex(soon.recommendations) == 0u,
      "and is the next action, ahead of the module the crash is in");
    Require(soon.quick_answer.kind == "crash" && soon.quick_answer.suspect_file == L"wheeler.dll" &&
              Contains(soon.quick_answer.headline, L"Wheeler ctd-fix"),
      "the mod stays named");
    Require(Contains(soon.quick_answer.action, en ? L"First reinstall the graphics driver" : L"먼저 그래픽 드라이버를") &&
              Contains(soon.quick_answer.action, L"Display 4101") &&
              Contains(soon.quick_answer.action, en ? L"14 s before the crash" : L"튕기기 14초 전") &&
              Contains(soon.quick_answer.action, en ? L"suspect Wheeler ctd-fix then" : L"그때 Wheeler ctd-fix을(를) 의심"),
      "but the driver is the first thing to try");
    Require(Contains(soon.quick_answer.why_not_certain, en ? L"does not prove" : L"단정할 수는 없습니다"),
      "and close in time is not called proof");
    bool soonEvidence = false;
    for (const auto& item : soon.evidence) {
      soonEvidence = soonEvidence || item.title == (en ? L"The graphics driver logged errors while the game ran"
                                                        : L"게임 중 그래픽 드라이버 오류가 기록됨");
    }
    Require(soonEvidence, "with the evidence item");

    // More than a minute later the driver error is evidence only.
    auto later = CrashIn(L"wheeler.dll", L"Wheeler ctd-fix");
    later.gpu_driver_log = log;
    later.dump_capture_unix = 1961u;
    BuildEvidenceAndSummary(later, lang);
    Require(gpuLines(later) == 0u && !Contains(later.quick_answer.action, en ? L"graphics driver" : L"그래픽 드라이버"),
      "an error from earlier in the session does not change the advice");

    // An error of a game being closed is no CTD to explain (ADR-0022).
    auto closing = CrashIn(L"wheeler.dll", L"Wheeler ctd-fix");
    closing.gpu_driver_log = log;
    closing.dump_capture_unix = 1914u;
    closing.forced_close.detected = true;
    closing.forced_close.kind = "alt_f4";
    closing.forced_close.seconds_before_crash = 0.2;
    BuildEvidenceAndSummary(closing, lang);
    Require(gpuLines(closing) == 0u && closing.quick_answer.case_id == "forced_close", "nor a forced close's");

    // A crash names its place: "none" is not worth a line on every report.
    auto clean = CrashIn(L"wheeler.dll", L"Wheeler ctd-fix");
    clean.gpu_driver_log = none;
    clean.dump_capture_unix = 20u;
    BuildEvidenceAndSummary(clean, lang);
    bool cleanEvidence = false;
    for (const auto& item : clean.evidence) {
      cleanEvidence = cleanEvidence ||
        item.title == (en ? L"Graphics driver events while the game ran" : L"게임 중 그래픽 드라이버 기록");
    }
    Require(!cleanEvidence && gpuLines(clean) == 0u, "a crash without driver errors says nothing of the driver");
  }

  // The newest error at or before the capture; a crash's log is read after
  // its dump and can hold later ones.
  const auto last = dt::LastGpuDriverProblemBefore(log, 1750u);
  Require(last && last->seconds_before_capture == 50u && last->name == L"nvlddmkm 153", "the newest one before the capture");
  Require(!dt::LastGpuDriverProblemBefore(log, 1400u) && !dt::LastGpuDriverProblemBefore(log, 0u) &&
            !dt::LastGpuDriverProblemBefore(none, 20u) && !dt::LastGpuDriverProblemBefore(dt::GpuDriverLog{}, 2000u),
    "none before it, no capture time, no errors, no log");

  // The error nearest to a freeze's last response, which was 30 s before the
  // helper read the heartbeat and named the dump (2026-12-22 14:25:54 UTC). It
  // read the driver log `delay` seconds later. Seconds before the response.
  constexpr std::int64_t kHeartbeatRead = 1797949554;
  const auto nearFreeze = [](const std::vector<std::pair<std::int64_t, std::uint32_t>>& beforeAndLevel,
                            std::int64_t delay = 44, std::wstring_view stem = L"SkyrimDiag_Hang_20261222_232554_199") {
    dt::GpuDriverLog freeze{};
    freeze.recorded = true;
    freeze.until_unix = static_cast<std::uint64_t>(kHeartbeatRead + delay);
    for (const auto& [before, level] : beforeAndLevel) {
      const auto id = static_cast<std::uint32_t>(freeze.events.size() + 1u);
      freeze.events.push_back({ L"nvlddmkm", id, level, static_cast<std::uint64_t>(kHeartbeatRead - 30 - before), L"" });
    }
    return dt::GpuDriverProblemNearFreeze(freeze, stem, 30.0);
  };
  const auto nearest = nearFreeze({ { 50, 2u }, { 5, 2u }, { -2, 3u }, { -20, 2u } });
  Require(nearest && nearest->seconds_before_response == -2.0 && nearest->name == L"nvlddmkm 3",
    "the nearest one, before or after the response");
  for (const std::int64_t delay : { -1, 0, 5, 44, 600 }) {
    Require(nearFreeze({ { 60, 2u } }, delay) && !nearFreeze({ { 61, 2u } }, delay),
      "a minute before counts, more does not, however long the capture took");
  }
  Require(nearFreeze({ { -60, 2u } }) && !nearFreeze({ { -61, 2u } }), "the same after the response");
  // UTC, +9, +5:45, -3:30 and +14: the reader's own time zone does not matter.
  for (const auto* time : { L"20261222_142554", L"20261222_232554", L"20261222_201054", L"20261222_105554", L"20261223_042554" }) {
    const auto found = nearFreeze({ { 5, 2u } }, 44, std::wstring(L"SkyrimDiag_Manual_") + time + L"_199");
    Require(found && found->seconds_before_response == 5.0, "the dump's name gives the same time in every time zone");
  }
  Require(!nearFreeze({ { 5, 2u } }, 44, L"renamed") && !nearFreeze({ { 5, 2u } }, 44, L"SkyrimDiag_Hang_20260230_232554_199"),
    "a dump without the time in its name has no known response time");
  Require(!nearFreeze({ { 1, 4u } }) && !nearFreeze({ { -31, 2u } }, 0) && !nearFreeze({}) &&
            !dt::GpuDriverProblemNearFreeze(dt::GpuDriverLog{}, L"SkyrimDiag_Hang_20261222_232554_199", 30.0),
    "no information event, event after the log was read, empty log or missing log");
}

// ADR-0025 (2026-11-06): the loads the helper records, as the analyzer reads them.
void TestLoadedSavesFile()
{
  namespace dt = skydiag::dump_tool;
  const auto dir = std::filesystem::temp_directory_path() / "skydiag_quick_answer_loaded_saves";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  const auto path = dir / skydiag::kLoadedSavesFileName;
  const auto write = [&](std::string_view text) {
    std::ofstream(path, std::ios::binary) << text;
  };
  write(R"({"version":1,"loads":[
    {"save_key":"aaaaaaaaaaaaaaaa","save_name":"Save75","loaded_unix":1000,"attempt_key":"10-1-5"},
    {"save_key":"bbbbbbbbbbbbbbbb","save_name":"Save76","loaded_unix":5000,"attempt_key":"10-1-9"},
    {"save_key":"cccccccccccccccc","save_name":"Save77","loaded_unix":200000,"attempt_key":"20-2-3"},
    {"save_name":"no key","loaded_unix":3000},
    {"save_key":"dddddddddddddddd","save_name":"no time"},
    "not an object"]})");
  const auto loads = dt::ReadLoadedSaves(path);
  Require(loads.size() == 3u && loads[0].name_utf8 == "Save75" && loads[1].loaded_unix == 5000u &&
            loads[2].attempt_key == "20-2-3",
    "rows without a key or a time are left out");

  auto other = dt::NewestOtherLoadedSave(loads, "bbbbbbbbbbbbbbbb", 6000u);
  Require(other && other->name_utf8 == "Save75", "another save, not the one that failed");
  other = dt::NewestOtherLoadedSave(loads, "cccccccccccccccc", 6000u);
  Require(other && other->name_utf8 == "Save76", "the newest other save");
  other = dt::NewestOtherLoadedSave(loads, "aaaaaaaaaaaaaaaa", 4000u);
  Require(!other, "a load after the capture is left out");
  other = dt::NewestOtherLoadedSave(loads, "aaaaaaaaaaaaaaaa", 5000u + 86400u);
  Require(other && other->name_utf8 == "Save76", "a day before the capture counts");
  other = dt::NewestOtherLoadedSave(loads, "aaaaaaaaaaaaaaaa", 5001u + 86400u);
  Require(!other, "older than a day is left out");
  Require(!dt::NewestOtherLoadedSave(loads, "", 6000u) && !dt::NewestOtherLoadedSave(loads, "aaaaaaaaaaaaaaaa", 0u),
    "no save key or no capture time: nothing");

  write(R"({"version":2,"loads":[{"save_key":"aaaaaaaaaaaaaaaa","loaded_unix":1000}]})");
  Require(dt::ReadLoadedSaves(path).empty(), "another version is not read");
  write("{ damaged");
  Require(dt::ReadLoadedSaves(path).empty(), "a damaged file tells nothing");
  std::filesystem::remove(path, ec);
  Require(dt::ReadLoadedSaves(path).empty(), "no file");
  std::filesystem::remove_all(dir, ec);
}

void TestReportReadability()
{
  using skydiag::dump_tool::EvidenceItem;
  using skydiag::dump_tool::EventRow;
  using skydiag::dump_tool::ReadableModName;
  using skydiag::dump_tool::ResourceRow;

  Require(ReadableModName(L"[NoDelete] 0444 Refraction on Critical Hit") == L"Refraction on Critical Hit" &&
            ReadableModName(L"[NoDelete] Echoes of Skyrim") == L"Echoes of Skyrim" &&
            ReadableModName(L"Val Serano - Pirate Follower") == L"Val Serano - Pirate Follower" &&
            ReadableModName(L"1000 Words") == L"1000 Words" && ReadableModName(L"[NoDelete]") == L"[NoDelete]" &&
            ReadableModName(L"[A] [B] 0137 Mod") == L"Mod",
    "modlist tags and the order number go, a name stays");

  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto build = [&](bool crash) {
      auto r = CrashIn(L"SmoothCam.dll", L"[NoDelete] 0137 SmoothCam");
      if (!crash) {
        r = AnalysisResult{};
        r.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261101_193046_489.dmp";
      }
      BuildEvidenceAndSummary(r, lang);  // the quick answer; the lists below replace the rest
      EvidenceItem slot{};
      slot.title = L"slot limit";
      slot.details = L"near the limit";
      slot.setup_note = true;
      EvidenceItem history{};
      history.title = L"history";
      history.details = L"first line\nsecond line";
      r.evidence = { slot, history };
      for (int i = 0; i < 50; ++i) {
        ResourceRow rr{};
        rr.t_ms = 1000.0 + i;
        rr.kind = L"nif";
        rr.path = L"meshes\\m" + std::to_wstring(i) + L".nif";
        rr.providers = { L"[NoDelete] 0444 Refraction on Critical Hit" };
        r.resources.push_back(rr);
      }
      const auto event = [](std::uint32_t i, skydiag::EventType type, std::wstring detail) {
        EventRow e{};
        e.i = i;
        e.t_ms = 2000.0 + i;
        e.type = static_cast<std::uint16_t>(type);
        e.type_name = skydiag::dump_tool::internal::EventTypeName(e.type);
        e.detail = std::move(detail);
        e.a = 7;
        return e;
      };
      for (std::uint32_t i = 0; i < 5; ++i) {
        r.events.push_back(event(i, skydiag::EventType::kThreadCreate, L"tid=1"));
      }
      r.events.push_back(event(5, skydiag::EventType::kMenuOpen, L"Loading Menu"));
      r.events.push_back(event(6, skydiag::EventType::kNote, L""));
      r.events.push_back(event(7, skydiag::EventType::kModuleLoad, L"DNSAPI.dll"));
      r.events.push_back(event(8, skydiag::EventType::kModuleLoad, L"NSI.dll"));
      r.recommendations = { L"[Check] do this first" };
      const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
      return skydiag::dump_tool::BuildReportText(r, summary, true);
    };

    const auto crash = build(true);
    const auto manual = build(false);
    Require(crash.find("ExceptionCode: 0x") != std::string::npos && manual.find("ExceptionCode:") == std::string::npos &&
              manual.find("ThreadId: 0") == std::string::npos,
      "no exception block without an exception");

    const auto at = [&](const std::string& text, const char* what) { return text.find(what); };
    const auto checklist = at(crash, en ? "Recommendations (checklist):" : "권장 조치(체크리스트):");
    const auto resources = at(crash, en ? "Recent resources" : "최근 리소스(");
    const auto events = at(crash, en ? "Last events" : "최근 이벤트(");
    const auto setup = at(crash, en ? "Setup notes" : "설치 환경 메모");
    Require(checklist != std::string::npos && checklist < resources && checklist < events && setup != std::string::npos &&
              checklist < setup,
      "the checklist comes before the long lists, and setup notes after it");
    Require(crash.find("slot limit") > setup && crash.find("history") < checklist, "a setup note is listed apart");
    Require(crash.find("  first line\n  second line\n") != std::string::npos, "every detail line is indented");
    Require(crash.find(en ? "(last 40 of 50; all of them are in *_SkyrimDiagSummary.json)"
                          : "(마지막 40개 / 전체 50개. 전체 목록은 *_SkyrimDiagSummary.json에 있습니다)") != std::string::npos &&
              crash.find("meshes\\m9.nif") == std::string::npos && crash.find("meshes\\m10.nif") != std::string::npos,
      "the newest 40 resources");
    // Text for people loses the tags; paths and the analysis keep the folder name.
    const std::string quick = crash.substr(0, at(crash, en ? "Details" : "자세한 분석"));
    Require(crash.find("providers=Refraction on Critical Hit") != std::string::npos &&
              crash.find("providers=[NoDelete]") == std::string::npos && quick.find("SmoothCam") != std::string::npos &&
              quick.find("[NoDelete]") == std::string::npos,
      "providers and the quick answer without modlist tags");
    Require(crash.find("[0-4] t_ms=2000.0-2004.0 ThreadCreate x5\n") != std::string::npos &&
              crash.find("[7-8] t_ms=2007.0-2008.0 ModuleLoad x2: DNSAPI.dll, NSI.dll\n") != std::string::npos,
      "a run of thread churn on one line, and a run of module loads with their names");
    Require(crash.find("Loading Menu\n") != std::string::npos && crash.find("Loading Menu a=") == std::string::npos &&
              crash.find("Note a=7 b=0 c=0 d=0\n") != std::string::npos,
      "raw words only for an event with no detail");
  }
}

// ADR-0035 (a 2026-11-16 report): a qqq shutdown that took over two minutes
// was captured as a freeze with the load flag set and answered "the game
// froze on a loading screen; suspected mod: usvfs_x64.dll". With the quit
// flag in the blackbox before it, the freeze reads as a slow shutdown.
void TestFreezeAfterQuitIsASlowShutdown()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto plain = EngineCallPathHang();
    BuildEvidenceAndSummary(plain, lang);
    auto r = EngineCallPathHang();
    r.quit_before_freeze.detected = true;
    r.quit_before_freeze.kind = "game_quit";
    BuildEvidenceAndSummary(r, lang);

    const auto& qa = r.quick_answer;
    Require(qa.kind == "slow_shutdown" && qa.case_id == "freeze_after_quit" && qa.likelihood == "none" &&
              qa.suspect_mod.empty() && qa.why_not_certain.empty() && qa.how_it_crashed.empty(),
      "a slow shutdown names no suspect");
    const std::wstring lead = en
      ? L"The game took long to close after you chose to quit (Quit in a menu, or qqq in the console). It is not a "
        L"freeze during play."
      : L"게임 종료(메뉴의 종료나 콘솔 qqq)를 고른 뒤 게임이 꺼지는 데 오래 걸린 것입니다. 플레이 중 멈춘 프리징이 아닙니다.";
    Require(qa.headline == lead, "the slow-shutdown headline");
    Require(qa.action.rfind(en ? L"Nothing to do." : L"따로 할 일은 없습니다.", 0) == 0, "nothing to do");
    RequirePlainWords(qa, "slow shutdown");

    Require(r.summary_sentence == lead + L" " + plain.summary_sentence, "summary prefix, the analysis after it");
    Require(r.suspects.size() == plain.suspects.size(), "the analysis stays");
    Require(!r.evidence.empty() &&
              r.evidence[0].title == (en ? L"A freeze after the game was told to quit (not a freeze in play)"
                                         : L"게임 종료 뒤의 멈춤(플레이 중 프리징 아님)") &&
              Contains(r.evidence[0].details, en ? L"quit flag (game_quit)" : L"종료 플래그(game_quit)"),
      "the slow-shutdown evidence item first");
    Require(!r.recommendations.empty() &&
              r.recommendations[0].rfind(en ? L"[Slow shutdown] " : L"[느린 종료] ", 0) == 0 &&
              skydiag::dump_tool::SelectNextActionIndex(r.recommendations) == 0u,
      "the slow-shutdown line is the next action");

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary["analysis"]["is_slow_shutdown"] == true && summary["analysis"]["is_hang_like"] == true,
      "summary JSON analysis flags");
    Require(summary["quit_before_freeze"]["kind"] == "game_quit", "summary JSON quit_before_freeze");
    Require(summary["quick_answer"]["kind"] == "slow_shutdown", "summary JSON quick answer");
    const auto plainSummary =
      skydiag::dump_tool::BuildSummaryJson(plain, std::filesystem::temp_directory_path(), L"stem", true);
    Require(!plainSummary.contains("quit_before_freeze") && plainSummary["analysis"]["is_slow_shutdown"] == false,
      "nothing for an ordinary freeze");
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, true);
    Require(report.find(en ? "Classification: SLOW_SHUTDOWN (not a freeze in play; game_quit)\n"
                           : "분류: 느린 종료 (플레이 중 프리징 아님; game_quit)\n") != std::string::npos,
      "the report line");

    // The flags follow the analyzer's judgement: a capture the analyzer took
    // for a freeze after a quit is no snapshot, even when its name and the
    // other signals here would make it one.
    AnalysisResult manual{};
    manual.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261116_235051_347.dmp";
    manual.quit_before_freeze.detected = true;
    manual.quit_before_freeze.kind = "game_quit";
    BuildEvidenceAndSummary(manual, lang);
    Require(manual.is_hang_like && !manual.is_snapshot_like && manual.quick_answer.case_id == "freeze_after_quit",
      "one judgement for the flags and the quick answer");
    const auto manualSummary =
      skydiag::dump_tool::BuildSummaryJson(manual, std::filesystem::temp_directory_path(), L"stem", true);
    Require(manualSummary["analysis"]["is_slow_shutdown"] == true && manualSummary["analysis"]["is_snapshot_like"] == false,
      "and in the summary JSON");

    auto forced = EngineCallPathHang();
    forced.quit_before_freeze.detected = true;
    forced.quit_before_freeze.kind = "forced_quit";
    BuildEvidenceAndSummary(forced, lang);
    Require(forced.quick_answer.headline.rfind(en ? L"The game took long to close after it was force-quit"
                                                  : L"게임을 강제로 끈(Alt+F4 등) 뒤", 0) == 0,
      "forced_quit wording");
  }

  // From the blackbox: the quit flag's kinds only, the newest one.
  {
    using skydiag::dump_tool::EventRow;
    namespace internal = skydiag::dump_tool::internal;
    const auto row = [](double t, std::uint64_t kind) {
      EventRow e{};
      e.t_ms = t;
      e.type = static_cast<std::uint16_t>(skydiag::EventType::kCloseRequest);
      e.a = kind;
      return e;
    };
    const auto K = [](skydiag::CloseRequestKind kind) { return static_cast<std::uint64_t>(kind); };
    Require(!internal::DetectQuitRequest({ row(1.0, K(skydiag::CloseRequestKind::kAltF4)),
                                           row(2.0, K(skydiag::CloseRequestKind::kWindowClose)),
                                           row(3.0, K(skydiag::CloseRequestKind::kCloseMessage)) })
               .detected,
      "other close requests are no quit");
    const auto quit = internal::DetectQuitRequest({ row(1.0, K(skydiag::CloseRequestKind::kForcedQuit)),
                                                    row(2.0, K(skydiag::CloseRequestKind::kAltF4)),
                                                    row(3.0, K(skydiag::CloseRequestKind::kGameQuit)) });
    Require(quit.detected && quit.kind == "game_quit", "the newest quit-flag request");
    Require(!internal::DetectQuitRequest({}).detected, "an empty blackbox");

    // Only for a freeze with no exception and no validated clean exit; then
    // it stays out of the crash history.
    AnalysisResult freeze{};
    freeze.events = { row(3.0, K(skydiag::CloseRequestKind::kGameQuit)) };
    internal::DetectSlowShutdown(/*hangLike=*/true, freeze);
    Require(freeze.quit_before_freeze.detected && internal::KeepsOutOfCrashHistory(freeze), "a freeze after a quit");
    auto play = freeze;
    internal::DetectSlowShutdown(/*hangLike=*/false, play);
    Require(!play.quit_before_freeze.detected && !internal::KeepsOutOfCrashHistory(play), "not a freeze");
    auto crash = freeze;
    crash.exc_code = 0xC0000005u;
    internal::DetectSlowShutdown(/*hangLike=*/true, crash);
    Require(!crash.quit_before_freeze.detected, "a crash is the forced-close path's");
    auto clean = freeze;
    clean.is_filtered_clean_exit = true;
    internal::DetectSlowShutdown(/*hangLike=*/true, clean);
    Require(!clean.quit_before_freeze.detected, "a validated clean exit says more");
    auto noQuit = freeze;
    noQuit.events = { row(3.0, K(skydiag::CloseRequestKind::kAltF4)) };
    internal::DetectSlowShutdown(/*hangLike=*/true, noQuit);
    Require(!noQuit.quit_before_freeze.detected && !internal::KeepsOutOfCrashHistory(noQuit), "no quit flag");

    auto timed = freeze;
    timed.has_blackbox = true;
    timed.blackbox_last_heartbeat_ms = 1000.;
    timed.wct_json_utf8 = R"({"capture":{"kind":"hang","secondsSinceHeartbeat":33,"thresholdSec":30}})";
    for (const auto kind : { skydiag::CloseRequestKind::kAltF4, skydiag::CloseRequestKind::kGameQuit,
                             skydiag::CloseRequestKind::kForcedQuit, skydiag::CloseRequestKind::kWindowClose }) {
      timed.events = { row(32000., K(kind)) };
      internal::DetectSlowShutdown(true, timed);
      Require(timed.freeze_close.relation == "close_after_stall" && !internal::KeepsOutOfCrashHistory(timed),
        "close after hang threshold must keep a real freeze");
    }
    timed.dump_path = L"SkyrimDiag_Hang_20261219_120000_000.dmp";
    timed.has_wct = true;
    BuildEvidenceAndSummary(timed, i18n::Language::kEnglish);
    const auto summary = skydiag::dump_tool::BuildSummaryJson(timed, std::filesystem::temp_directory_path(), L"stem", false);
    Require(timed.quick_answer.kind == "freeze" && Contains(timed.quick_answer.context_note, L"before the close request") &&
            !Contains(timed.quick_answer.headline, L"before the close request") &&
            summary["quick_answer"]["context_note"] == WideToUtf8(timed.quick_answer.context_note) &&
            summary["freeze_close"]["seconds_after_heartbeat"] == 31 &&
            summary["freeze_close"]["relation"] == "close_after_stall" && !summary.contains("quit_before_freeze"),
      "the player and technical report both keep the freeze first");
    timed.events.push_back(row(31000., K(skydiag::CloseRequestKind::kGameQuit)));
    internal::DetectSlowShutdown(true, timed);
    Require(timed.quit_before_freeze.detected && timed.freeze_close.relation == "quit_within_threshold",
      "at the threshold the earlier quit takes precedence over a later close");
    timed.events = { row(10000., K(skydiag::CloseRequestKind::kGameQuit)) };
    internal::DetectSlowShutdown(true, timed);
    Require(timed.quit_before_freeze.detected && timed.freeze_close.relation == "quit_within_threshold" &&
            timed.freeze_close.seconds_after_heartbeat == 9.0, "the quit did not necessarily precede the stall");
    timed.events = { row(32000., K(skydiag::CloseRequestKind::kForcedQuit)) };
    timed.wct_json_utf8 = R"({"capture":{"kind":"hang","secondsSinceHeartbeat":3,"thresholdSec":30}})";
    internal::DetectSlowShutdown(true, timed);
    Require(timed.quit_before_freeze.detected && timed.freeze_close.relation == "quit_time_unknown",
      "a stale or incomplete hang decision cannot disprove a quit");
    timed.wct_json_utf8 = R"({"capture":{"kind":"manual","secondsSinceHeartbeat":33,"thresholdSec":30}})";
    internal::DetectSlowShutdown(true, timed);
    Require(!timed.quit_before_freeze.detected && timed.freeze_close.relation.empty(),
      "a manual capture does not establish a shutdown hang");
    timed.incident_capture_kind = "manual";
    timed.wct_json_utf8 = "invalid";
    EventRow mark{};
    mark.type = static_cast<std::uint16_t>(skydiag::EventType::kHangMark);
    timed.events.push_back(mark);
    internal::DetectSlowShutdown(true, timed);
    BuildEvidenceAndSummary(timed, i18n::Language::kEnglish);
    Require(timed.is_manual_capture && !timed.quit_before_freeze.detected && timed.freeze_close.relation.empty(),
      "a manual manifest alone prevents a shutdown classification even with a hang marker");
  }
}

void TestForcedClose()
{
  using skydiag::dump_tool::ExplainFaultInstruction;
  using skydiag::dump_tool::FaultRecord;
  const auto crash = []() {
    auto r = CrashIn(L"PrismaUI.dll", L"PrismaUI");
    r.exc_addr = 0x7FF7055F0000ull;
    r.exc_info = { 8, 0x7FF7055F0000ull };
    FaultRecord fault{};
    fault.exception_address = r.exc_addr;
    fault.access_kind = 8;
    fault.address = r.exc_addr;
    r.fault_instruction = ExplainFaultInstruction(fault, nullptr, 0);
    r.fault_instruction.target_state = "freed";
    r.suspects.push_back(SuspectItem{});
    r.suspects.back().module_filename = L"PrismaUI.dll";
    r.suspects.back().confidence_level = i18n::ConfidenceLevel::kMedium;
    return r;
  };
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    auto plain = crash();
    BuildEvidenceAndSummary(plain, lang);
    auto r = crash();
    r.forced_close.detected = true;
    r.forced_close.kind = "alt_f4";
    r.forced_close.seconds_before_crash = 0.8;
    BuildEvidenceAndSummary(r, lang);

    const auto& qa = r.quick_answer;
    Require(qa.kind == "forced_close" && qa.case_id == "forced_close" && qa.likelihood == "none" &&
              qa.suspect_mod.empty() && qa.why_not_certain.empty() && qa.how_it_crashed.empty(),
      "a forced close names no suspect");
    Require(qa.headline == (en ? L"This error happened while you force-quit the game (Alt+F4). It is not a crash during "
                                 L"play. Saves are usually unaffected."
                               : L"Alt+F4로 게임을 강제 종료하는 과정에서 난 오류입니다. 플레이 중에 튕긴 CTD가 "
                                 L"아닙니다. 세이브에는 보통 영향이 없습니다."),
      "the forced-close headline");
    Require(qa.action == (en ? L"Nothing to do." : L"따로 할 일은 없습니다."), "nothing to do");
    RequirePlainWords(qa, "forced close");

    // The summary sentence leads with it and keeps the analysis after it.
    const std::wstring lead = en ? L"This error happened while you force-quit the game (Alt+F4). It is not a crash "
                                   L"during play. "
                                 : L"Alt+F4로 게임을 강제 종료하는 과정에서 난 오류입니다. 플레이 중에 튕긴 CTD가 아닙니다. ";
    Require(r.summary_sentence == lead + plain.summary_sentence, "summary prefix");
    Require(r.suspects.size() == plain.suspects.size() && r.fault_instruction.verdict == "bad_jump",
      "the analysis stays");

    Require(!r.evidence.empty() &&
              r.evidence[0].title == (en ? L"Error during a forced close (not a CTD)" : L"강제 종료 중 오류(CTD 아님)") &&
              r.evidence[0].confidence_level == i18n::ConfidenceLevel::kHigh &&
              Contains(r.evidence[0].details, en ? L"Alt+F4 0.8 s before this error" : L"0.8초 전 Alt+F4 입력"),
      "the forced-close evidence item first");
    Require(r.evidence.size() == plain.evidence.size() + 1u, "the rest of the evidence stays");
    Require(!r.recommendations.empty() &&
              r.recommendations[0].rfind(en ? L"[Forced close] " : L"[강제 종료] ", 0) == 0 &&
              skydiag::dump_tool::SelectNextActionIndex(r.recommendations) == 0u,
      "the forced-close line is the next action");
    for (const auto& text : r.recommendations) {
      Require(!Contains(text, L"real CTD") && !Contains(text, L"실제 CTD"), "never called a real CTD");
    }

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
    Require(summary["analysis"]["is_forced_close"] == true && summary["analysis"]["is_crash_like"] == true,
      "summary JSON analysis flags");
    Require(summary.contains("forced_close") && summary["forced_close"].value("kind", "") == "alt_f4" &&
              summary["forced_close"].value("seconds_before_crash", -1.0) == 0.8 &&
              summary["forced_close"].value("window_seconds", -1.0) == 10.0,
      "summary JSON forced_close");
    Require(summary["quick_answer"]["kind"] == "forced_close", "summary JSON quick answer");
    Require(summary["fault_instruction"]["target_state"] == "freed", "summary JSON target_state");
    Require(!skydiag::dump_tool::BuildSummaryJson(plain, std::filesystem::temp_directory_path(), L"stem", true)
               .contains("forced_close"),
      "no field for an ordinary crash");

    const auto report = skydiag::dump_tool::BuildReportText(r, summary, true);
    Require(report.find(en ? "Classification: FORCED_CLOSE (not a CTD; alt_f4, 0.8 s before the error)\n"
                           : "분류: 강제 종료 (CTD 아님; alt_f4, 오류 0.8초 전)\n") != std::string::npos,
      "the report line");
    Require(report.find(std::string(en ? "FaultInstruction: " : "예외 명령어: ") + "execute 0x7FF7055F0000 (freed) -> bad_jump") !=
              std::string::npos,
      "the report's fault instruction says freed");
  }

  // The other kinds keep to the player's own action.
  struct KindCase
  {
    const char* kind;
    const wchar_t* en;
    const wchar_t* ko;
  };
  for (const auto& c : { KindCase{ "window_close", L"This error happened while you closed the game window.",
                                   L"게임 창을 닫아 게임을 종료하는 과정에서 난 오류입니다." },
                         KindCase{ "close_message", L"This error happened while you closed the game window.",
                                   L"게임 창을 닫아 게임을 종료하는 과정에서 난 오류입니다." },
                         KindCase{ "game_quit", L"This error happened while the game was closing after you chose to quit.",
                                   L"게임 종료를 고른 뒤 게임이 닫히는 과정에서 난 오류입니다." },
                         KindCase{ "forced_quit",
                                   L"This error happened while the game was being force-quit (Alt+F4 or similar). It is "
                                   L"not a crash during play. Saves are usually unaffected.",
                                   L"게임을 강제로 끄는 과정(Alt+F4 등)에서 난 오류입니다. 플레이 중에 튕긴 CTD가 아닙니다. "
                                   L"세이브에는 보통 영향이 없습니다." } }) {
    for (const auto lang : kLanguages) {
      const bool en = lang == i18n::Language::kEnglish;
      auto r = crash();
      r.forced_close.detected = true;
      r.forced_close.kind = c.kind;
      r.forced_close.seconds_before_crash = 2.0;
      BuildEvidenceAndSummary(r, lang);
      Require(r.quick_answer.headline.rfind(en ? c.en : c.ko, 0) == 0, c.kind);
    }
  }

  // From the blackbox: the newest Crash event 0.8 s after a CloseRequest.
  {
    using skydiag::dump_tool::EventRow;
    namespace internal = skydiag::dump_tool::internal;
    const auto row = [](double t, skydiag::EventType type, std::uint64_t a, std::uint64_t b = 0, std::uint64_t c = 0) {
      EventRow e{};
      e.t_ms = t;
      e.type = static_cast<std::uint16_t>(type);
      e.a = a;
      e.b = b;
      e.c = c;
      return e;
    };
    const std::vector<EventRow> events = {
      row(1000.0, skydiag::EventType::kHeartbeat, 0),
      row(120000.0, skydiag::EventType::kCloseRequest, 1, 0x0112, 0xF060),
      row(120800.0, skydiag::EventType::kCrash, 0xC0000005u),
    };
    const auto fc = internal::DetectForcedClose(events);
    Require(fc.detected && fc.kind == "alt_f4" && fc.seconds_before_crash > 0.79 && fc.seconds_before_crash < 0.81,
      "detected from the blackbox");
    Require(!internal::DetectForcedClose({ events[0], events[2] }).detected, "no close request, no forced close");
    Require(internal::EventTypeName(events[1].type) == L"CloseRequest", "the event's name");
    Require(internal::FormatEventDetail(events[1].type, 1, 0x0112, 0xF060, 0) ==
              L"kind=alt_f4 msg=0x0112 wparam=0xF060 sent",
      "the event's detail");
    Require(internal::FormatEventDetail(events[1].type, 1, 0x0104, 0x73, 1) == L"kind=alt_f4 msg=0x0104 wparam=0x0073 posted",
      "a posted key-down");
    Require(internal::FormatEventDetail(events[1].type, 4, 0, 1, 0) == L"kind=game_quit quit_flag reason=menu_open",
      "game quit detail");
    Require(internal::FormatEventDetail(events[1].type, 1, 0, 0, 3) == L"kind=alt_f4 keys_held", "the key sampler");
    Require(internal::FormatEventDetail(events[1].type, 1, 0, 0, 4) == L"kind=alt_f4 keys_held_at_crash",
      "keys held at the crash");
    Require(internal::FormatEventDetail(events[1].type, 5, 0, 3, 2) ==
              L"kind=forced_quit quit_flag reason=no_menu_no_keys",
      "quit flag source");
    Require(internal::FormatEventDetail(events[1].type, 5, 0, 3, 0) ==
              L"kind=forced_quit quit_flag reason=no_menu_no_keys",
      "forced quit detail");
  }

  // ADR-0022 (2026-11-17): qqq, a shutdown of over two minutes (MO2's usvfs),
  // and a crash in it: still a forced-close error, kept out of the crash
  // history, and the summary JSON gives no window for the quit flag.
  {
    using skydiag::dump_tool::EventRow;
    namespace internal = skydiag::dump_tool::internal;
    const auto row = [](double t, skydiag::EventType type, std::uint64_t a, std::uint64_t c = 0, std::uint64_t d = 0) {
      EventRow e{};
      e.t_ms = t;
      e.type = static_cast<std::uint16_t>(type);
      e.a = a;
      e.c = c;
      e.d = d;
      return e;
    };
    const std::vector<EventRow> slow = {
      row(1000.0, skydiag::EventType::kHeartbeat, 0),
      row(100000.0, skydiag::EventType::kCloseRequest, 4, 1, 2),
      row(100300.0, skydiag::EventType::kCloseRequest, 3),
      row(230000.0, skydiag::EventType::kCrash, 0xC0000005u),
    };
    const auto fc = internal::DetectForcedClose(slow);
    Require(fc.detected && fc.kind == "game_quit" && fc.seconds_before_crash > 129.99 && fc.seconds_before_crash < 130.01,
      "a crash 130 s after qqq is a forced close");
    Require(!internal::DetectForcedClose({ slow[0], slow[2], slow[3] }).detected,
      "a close message alone keeps the 10 s window");
    const std::vector<EventRow> lateAltF4 = {
      row(100000.0, skydiag::EventType::kCloseRequest, 1, 0, 3),
      row(230000.0, skydiag::EventType::kCrash, 0xC0000005u),
    };
    Require(!internal::DetectForcedClose(lateAltF4).detected, "Alt+F4 seen by the keys keeps the 10 s window");

    for (const auto lang : kLanguages) {
      const bool en = lang == i18n::Language::kEnglish;
      auto r = crash();
      r.events = slow;
      r.forced_close = fc;
      BuildEvidenceAndSummary(r, lang);
      Require(r.quick_answer.kind == "forced_close", "the quick answer is a forced close");
      Require(r.quick_answer.headline.rfind(en ? L"This error happened while the game was closing after you chose to quit."
                                               : L"게임 종료를 고른 뒤 게임이 닫히는 과정에서 난 오류입니다.",
                0) == 0,
        "the quit headline");
      Require(internal::KeepsOutOfCrashHistory(r), "kept out of the crash history");
      Require(!r.evidence.empty() &&
                Contains(r.evidence[0].details, en ? L"130.0 s before this error" : L"이 오류 130.0초 전"),
        "the evidence gives the real time");
      const auto summary =
        skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", true);
      Require(summary["analysis"]["is_forced_close"] == true && summary["forced_close"]["kind"] == "game_quit" &&
                summary["forced_close"]["seconds_before_crash"] == 130.0 &&
                !summary["forced_close"].contains("window_seconds"),
        "summary JSON: no window for the quit flag");
    }
  }

  // A validated clean exit says more (code 0) and wins.
  auto clean = crash();
  clean.forced_close.detected = true;
  clean.forced_close.kind = "alt_f4";
  clean.is_filtered_clean_exit = true;
  BuildEvidenceAndSummary(clean, i18n::Language::kEnglish);
  Require(clean.quick_answer.kind == "clean_exit", "clean exit first");

  // Alt+F4 from Main::quitGame (from_quit_flag=true) has no window_seconds in
  // summary JSON, and slow shutdown after Alt+F4 names Alt+F4 (not menu quit).
  {
    auto altF4Quit = crash();
    altF4Quit.forced_close.detected = true;
    altF4Quit.forced_close.kind = "alt_f4";
    altF4Quit.forced_close.seconds_before_crash = 45.0;
    altF4Quit.forced_close.from_quit_flag = true;
    BuildEvidenceAndSummary(altF4Quit, i18n::Language::kEnglish);
    const auto summary =
      skydiag::dump_tool::BuildSummaryJson(altF4Quit, std::filesystem::temp_directory_path(), L"stem", true);
    Require(
      summary["forced_close"]["kind"] == "alt_f4" && !summary["forced_close"].contains("window_seconds"),
      "Alt+F4 from Main::quitGame omits window_seconds");

    AnalysisResult slowAltF4{};
    slowAltF4.dump_path = L"C:\\out\\SkyrimDiag_Hang_20261119_120000_000.dmp";
    slowAltF4.quit_before_freeze.detected = true;
    slowAltF4.quit_before_freeze.kind = "alt_f4";
    slowAltF4.freeze_analysis.has_analysis = true;
    slowAltF4.freeze_analysis.state_id = "freeze_candidate";
    BuildEvidenceAndSummary(slowAltF4, i18n::Language::kEnglish);
    Require(
      Contains(slowAltF4.quick_answer.headline, L"Alt+F4") &&
        !Contains(slowAltF4.quick_answer.headline, L"chose to quit"),
      "slow shutdown after Alt+F4 must name Alt+F4, not menu Quit");
  }
}

void TestTaggedInferredModNameUsesInsideModDoubt()
{
  // When inferred_mod_name carries an MO2 tag prefix (e.g. "[Combat] FooMod"),
  // ReadableModName strips the tag on lead.name; SetDoubtForCrash must compare
  // against ReadableModName(r.inferred_mod_name) so a crash inside the mod
  // gets inside-mod doubt instead of "crashed elsewhere".
  AnalysisResult r{};
  r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261119_120000_000.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = L"OtherHelper.dll";
  r.inferred_mod_name = L"[Combat] FooMod";
  ActionableCandidate cand{};
  cand.status_id = "cross_validated";
  cand.confidence_level = i18n::ConfidenceLevel::kHigh;
  cand.display_name = L"[Combat] FooMod";
  cand.mod_name = L"[Combat] FooMod";
  cand.module_filename = L"FooMain.dll";
  cand.supporting_families = { "crash_logger_frame", "actionable_stack" };
  r.actionable_candidates.push_back(std::move(cand));

  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  Require(
    Contains(r.quick_answer.why_not_certain, L"inside this mod"),
    "tagged inferred_mod_name must still match lead.name for inside-mod doubt");
}

void TestSystemDllCrashWithConflictingCandidates()
{
  // When a crash lands in a system DLL (e.g. ucrtbase.dll) and a High stack
  // suspect conflicts with an object ref (so top candidate has no
  // crash_logger_frame), Quick Answer and summary must report the conflict at
  // Medium instead of falling through to suspects[0] at High.
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261118_192601_478.dmp";
    r.exc_code = 0xC0000409u;
    r.fault_module_filename = L"ucrtbase.dll";
    r.fault_module_plus_offset = L"ucrtbase.dll+0xc2b24";
    r.suspects_from_stackwalk = true;

    SuspectItem highSuspect{};
    highSuspect.module_filename = L"winmm.dll";
    highSuspect.confidence_level = i18n::ConfidenceLevel::kHigh;
    highSuspect.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kHigh);
    highSuspect.score = 24u;
    r.suspects.push_back(std::move(highSuspect));

    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"OtherMod.esp";
    ref.best_object_type = L"Character*";
    ref.best_location = L"RCX";
    ref.relevance_score = 13u;
    r.crash_logger_object_refs.push_back(std::move(ref));

    // A BGSLocation* reference must be ignored as location context, not added as a candidate.
    AnalysisResult::CrashLoggerModReference locRef{};
    locRef.esp_name = L"KhajiitWillFollow.esp";
    locRef.best_object_type = L"BGSLocation*";
    locRef.best_location = L"RDX";
    locRef.relevance_score = 14u;
    r.crash_logger_object_refs.push_back(std::move(locRef));

    BuildEvidenceAndSummary(r, lang);
    Require(r.actionable_candidates.size() == 2u, "system crash conflict must keep only the 2 real candidates (no BGSLocation)");
    Require(r.actionable_candidates[0].status_id == "conflicting", "top candidate must be conflicting");
    Require(r.quick_answer.likelihood == "medium",
            "system crash conflict must stay Medium, not fall through to High suspect");
    Require(Contains(r.quick_answer.why_not_certain, L"OtherMod.esp") ||
              Contains(r.quick_answer.why_not_certain, L"winmm.dll"),
            "system crash conflict must explain the competing mod");
    if (lang == i18n::Language::kEnglish) {
      Require(Contains(r.summary_sentence, L"conflicting candidates"),
              "English system crash summary must report conflicting candidates");
    } else {
      Require(Contains(r.summary_sentence, L"신호 충돌"),
              "Korean system crash summary must report conflicting candidates");
    }
  }
}

void TestHookFrameworkCrashWithConflictingCandidates()
{
  // Same conflict guard for hook-framework victim crashes (e.g. hdtsmp64.dll).
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261129_120000_000.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"hdtsmp64.dll";
    r.fault_module_plus_offset = L"hdtsmp64.dll+0x1234";
    r.suspects_from_stackwalk = true;

    SuspectItem highSuspect{};
    highSuspect.module_filename = L"ModA.dll";
    highSuspect.confidence_level = i18n::ConfidenceLevel::kHigh;
    highSuspect.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kHigh);
    highSuspect.score = 24u;
    r.suspects.push_back(std::move(highSuspect));

    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"ModB.esp";
    ref.best_object_type = L"Character*";
    ref.best_location = L"RCX";
    ref.relevance_score = 13u;
    r.crash_logger_object_refs.push_back(std::move(ref));

    BuildEvidenceAndSummary(r, lang);
    Require(r.actionable_candidates.size() == 2u, "hook-framework crash conflict must keep both candidates");
    Require(r.actionable_candidates[0].status_id == "conflicting", "top candidate must be conflicting");
    Require(r.quick_answer.likelihood == "medium",
            "hook-framework conflict must stay Medium, not fall through to High suspect");
    if (lang == i18n::Language::kEnglish) {
      Require(Contains(r.summary_sentence, L"conflicting candidates"),
              "English hook-framework summary must report conflicting candidates");
    } else {
      Require(Contains(r.summary_sentence, L"신호 충돌"),
              "Korean hook-framework summary must report conflicting candidates");
    }
  }
}

void TestDllCandidateSummaryUsesModuleFilenameNotEsp()
{
  // A merged candidate carrying both plugin_name (.esp) and module_filename
  // (.dll) must never be phrased as "DLL candidate Foo.esp" / "DLL 후보 Foo.esp".
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261125_173032_337.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"SkyrimSE.exe";
    r.fault_module_plus_offset = L"SkyrimSE.exe+0x1234";
    r.suspects_from_stackwalk = true;

    SuspectItem s{};
    s.module_filename = L"SkyrimPoE.dll";
    s.inferred_mod_name = L"SkyrimPoE";
    s.confidence_level = i18n::ConfidenceLevel::kLow;
    s.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kLow);
    s.score = 6u;
    r.suspects.push_back(std::move(s));

    r.crash_logger_probable_streak_eligible = true;
    r.crash_logger_probable_streak_module = L"SkyrimPoE.dll";
    r.crash_logger_probable_streak_length = 4u;

    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"SkyrimPoE.esp";
    ref.best_object_type = L"SpellItem*";
    ref.best_location = L"RCX";
    ref.relevance_score = 13u;
    r.crash_logger_object_refs.push_back(std::move(ref));

    BuildEvidenceAndSummary(r, lang);
    Require(!r.actionable_candidates.empty(), "merged candidate must be built");
    if (lang == i18n::Language::kEnglish) {
      Require(Contains(r.summary_sentence, L"DLL candidate SkyrimPoE.dll"),
              "English summary must name the DLL file in 'DLL candidate'");
      Require(!Contains(r.summary_sentence, L"DLL candidate SkyrimPoE.esp"),
              "English summary must not call an .esp a DLL candidate");
    } else {
      Require(Contains(r.summary_sentence, L"DLL 후보 SkyrimPoE.dll"),
              "Korean summary must name the DLL file in 'DLL 후보'");
      Require(!Contains(r.summary_sentence, L"DLL 후보 SkyrimPoE.esp"),
              "Korean summary must not call an .esp a DLL candidate");
    }
    bool sawDllRec = false;
    for (const auto& rec : r.recommendations) {
      Require(!Contains(rec, L"DLL candidate SkyrimPoE.esp") && !Contains(rec, L"DLL 후보 SkyrimPoE.esp"),
              "recommendations must not call an .esp a DLL candidate");
      if (Contains(rec, L"DLL candidate SkyrimPoE.dll") || Contains(rec, L"DLL 후보 SkyrimPoE.dll")) {
        sawDllRec = true;
      }
    }
    Require(sawDllRec, "recommendations must name SkyrimPoE.dll as DLL candidate");
  }
}

void TestActivelyRunningBlockedGameThreadIsLow()
{
  // A worker running across both WCT passes with another running thread in
  // its job pool must be surfaced at Low confidence.
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto* runningPeer = en ? L"Another thread in the same job pool was also running"
                                 : L"같은 작업 풀의 다른 스레드도 실행 중";
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Hang_20261127_191407_925.dmp";
    r.is_hang_like = true;
    r.freeze_analysis.has_analysis = true;
    r.freeze_analysis.state_id = "freeze_candidate";
    r.suspects_from_stackwalk = true;
    r.suspects_from_main_thread = true;
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.wait_class = "sync";
    r.main_thread_wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_wait.blocked_thread_tid = 54240u;
    r.main_thread_wait.blocked_module = L"DtryKeyUtil.dll";
    r.main_thread_wait.blocked_mod_name = L"PaulMix's dTry Key Utils extend";
    r.main_thread_wait.blocked_state = "running_in_plugin";
    r.main_thread_wait.blocked_top = L"ucrtbase.dll!fwrite";
    r.main_thread_wait.blocked_thread_count = 1u;
    r.main_thread_wait.blocked_thread_wct_running = true;

    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.case_id == "blocked_thread", "actively running worker still reports blocked_thread case");
    Require(r.quick_answer.likelihood == "low", "actively running worker must be Low, not Medium");
    Require(!Contains(r.quick_answer.action, L"Disable or update") &&
              !Contains(r.quick_answer.action, L"끄거나 업데이트"),
            "actively running Quick Answer action must not tell user to disable/update immediately");
    Require(!Contains(r.quick_answer.action, en ? L"verify its version and requirements" : L"버전·선행 모드를 점검"),
            "actively running workers keep their freeze-specific action");
    Require(Contains(r.quick_answer.action, L"appears in the same freeze again") ||
              Contains(r.quick_answer.action, L"같은 프리징이 반복될 때도"),
            "actively running Quick Answer action must advise confirming repetition first");
    Require(Contains(r.quick_answer.why_not_certain,
              en ? L"another worker of the same kind were still running"
                 : L"같은 종류의 다른 작업 스레드도 계속 실행 중"),
            "actively running Quick Answer doubt line must mention the other running worker");
    RequirePlainWords(r.quick_answer, "actively running blocked thread");
    Require(!r.actionable_candidates.empty() &&
              r.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kLow,
            "actively running worker candidate must be Low");
    Require(Contains(r.summary_sentence, runningPeer), "summary must mention the other running thread in the same pool");
    if (lang == i18n::Language::kEnglish) {
      Require(Contains(r.summary_sentence, L"Running across WCT passes") &&
                Contains(r.summary_sentence, L"Confidence: Low"),
              "English summary must note WCT Running and Low confidence");
    } else {
      Require(Contains(r.summary_sentence, L"WCT 2회 관측 모두 실행 중") &&
                Contains(r.summary_sentence, L"신뢰도: 낮음"),
              "Korean summary must note WCT Running and Low confidence");
    }

    bool sawLowBlockedEvidence = false;
    for (const auto& ev : r.evidence) {
      const bool isBlockedTitle =
        Contains(ev.title, L"waited for was inside plugin code") ||
        Contains(ev.title, L"기다린 게임 스레드가 플러그인 코드 안에");
      if (isBlockedTitle) {
        Require(ev.confidence_level == i18n::ConfidenceLevel::kLow,
                "actively running blocked-thread evidence must be Low");
        Require(Contains(ev.details, L"Running across passes") ||
                  Contains(ev.details, L"WCT: 2회 관측 모두 실행 중"),
                "actively running blocked-thread evidence must note WCT Running");
        Require(Contains(ev.details, en ? L"as was another thread in the same job pool (same start address)"
                                        : L"같은 작업 풀(시작 주소가 같음)의 다른 스레드도 실행 중"),
                "blocked-thread evidence must identify the running peer and its matching start address");
        sawLowBlockedEvidence = true;
      }
    }
    Require(sawLowBlockedEvidence, "actively running blocked-thread evidence item must exist");

    bool sawCautiousRec = false;
    for (const auto& rec : r.recommendations) {
      if (Contains(rec, L"[Main thread]") || Contains(rec, L"[메인 스레드]")) {
        Require(!Contains(rec, L"Disable or update") && !Contains(rec, L"끄거나 업데이트"),
                "actively running recommendation must not unconditionally tell user to disable/update");
        if (Contains(rec, L"confirm whether it repeats") || Contains(rec, L"같은 패턴이 반복되는지 확인")) {
          Require(Contains(rec, runningPeer), "recommendation must mention the other running thread in the same pool");
          sawCautiousRec = true;
        }
      }
    }
    Require(sawCautiousRec, "actively running recommendation must advise confirming repetition first");
  }
}

// ADR-0009 addendum (2026-11-30): a worker that was the only running thread
// of its job pool stays Medium, and nothing says it was demoted for a peer.
void TestSoleRunningBlockedGameThreadStaysMedium()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Hang_20261127_191407_925.dmp";
    r.is_hang_like = true;
    r.freeze_analysis.has_analysis = true;
    r.freeze_analysis.state_id = "freeze_candidate";
    r.suspects_from_stackwalk = true;
    r.suspects_from_main_thread = true;
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.wait_class = "sync";
    r.main_thread_wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_wait.blocked_thread_tid = 54240u;
    r.main_thread_wait.blocked_module = L"DtryKeyUtil.dll";
    r.main_thread_wait.blocked_mod_name = L"PaulMix's dTry Key Utils extend";
    r.main_thread_wait.blocked_state = "running_in_plugin";
    r.main_thread_wait.blocked_top = L"ucrtbase.dll!fwrite";
    r.main_thread_wait.blocked_thread_count = 1u;
    r.main_thread_wait.blocked_thread_wct_running = false;

    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.case_id == "blocked_thread" && r.quick_answer.likelihood == "medium",
            "a sole running worker of its pool stays Medium");
    const auto noPeerText = [](const std::wstring& text) {
      return !Contains(text, L"same job pool") && !Contains(text, L"같은 작업 풀") &&
             !Contains(text, L"Running across") && !Contains(text, L"2회 관측 모두 실행 중") &&
             !Contains(text, L"another worker of the same kind") && !Contains(text, L"같은 종류의 다른 작업 스레드");
    };
    Require(noPeerText(r.summary_sentence), "a sole runner's summary does not claim a running peer");
    Require(noPeerText(r.quick_answer.why_not_certain), "a sole runner's quick answer does not claim a running peer");
    for (const auto& ev : r.evidence) {
      Require(noPeerText(ev.details), "a sole runner's evidence does not claim a running peer");
    }
    for (const auto& rec : r.recommendations) {
      Require(noPeerText(rec), "a sole runner's recommendations do not claim a running peer");
    }
  }
}

void TestDeepFirstActionableProbableDecaysWeight()
{
  // Depth decay for first_actionable_probable:
  //   depth <= 2 -> weight 6 (strongFrameOnly -> "related", triggers conflict)
  //   depth 3..5 -> weight 4 ("reference_clue")
  //   depth >= 6 -> weight 2 ("reference_clue", does not trigger conflict)
  auto makeBase = [](std::size_t depth, bool withCompetingStack) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261129_130000_000.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"SkyrimSE.exe";
    r.fault_module_plus_offset = L"SkyrimSE.exe+0x1234";
    r.suspects_from_stackwalk = withCompetingStack;
    if (withCompetingStack) {
      SuspectItem s{};
      s.module_filename = L"RealSuspect.dll";
      s.confidence_level = i18n::ConfidenceLevel::kMedium;
      s.confidence = L"Medium";
      s.score = 16u;
      r.suspects.push_back(std::move(s));
    }
    r.crash_logger_first_actionable_probable_eligible = true;
    r.crash_logger_first_actionable_probable_module = L"Bystander.dll";
    r.crash_logger_first_actionable_probable_depth = depth;
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    return r;
  };

  const auto shallow = makeBase(0u, false);
  Require(!shallow.actionable_candidates.empty(), "shallow frame produces a candidate");
  Require(shallow.actionable_candidates[0].score == 6u, "depth 0 first actionable frame has weight 6");
  Require(shallow.actionable_candidates[0].status_id == "related",
          "depth 0 first actionable frame reaches strongFrameOnly related status");

  const auto mid = makeBase(3u, false);
  Require(!mid.actionable_candidates.empty(), "mid-depth frame produces a candidate");
  Require(mid.actionable_candidates[0].score == 4u, "depth 3 first actionable frame decays to weight 4");
  Require(mid.actionable_candidates[0].status_id == "reference_clue",
          "depth 3 first actionable frame stays reference_clue");

  const auto deep = makeBase(6u, false);
  Require(!deep.actionable_candidates.empty(), "deep frame still produces a candidate");
  Require(deep.actionable_candidates[0].score == 2u, "depth 6 first actionable frame decays to weight 2");
  Require(deep.actionable_candidates[0].status_id == "reference_clue",
          "depth 6 first actionable frame stays reference_clue");

  const auto deepWithStack = makeBase(6u, true);
  Require(deepWithStack.actionable_candidates.size() >= 2u, "both candidates present");
  Require(deepWithStack.actionable_candidates[0].module_filename == L"RealSuspect.dll",
          "strong stack suspect outranks depth-6 bystander");
  Require(deepWithStack.actionable_candidates[0].status_id != "conflicting",
          "depth-6 bystander must not trigger conflict against strong stack suspect");
}

void TestDeepProbableStreakDoesNotBeatDirectFault()
{
  // Depth-0 direct fault (DMMF.dll) must outrank a deep caller streak (depth 7)
  // even when the caller also has a matching .esp object reference.
  AnalysisResult r{};
  r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261125_173032_337.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = L"DynamicMagicModificationFramework.dll";
  r.fault_module_plus_offset = L"DynamicMagicModificationFramework.dll+0x53e2c";
  r.suspects_from_stackwalk = true;

  SuspectItem direct{};
  direct.module_filename = L"DynamicMagicModificationFramework.dll";
  direct.inferred_mod_name = L"DMMF";
  direct.confidence_level = i18n::ConfidenceLevel::kMedium;
  direct.confidence = L"Medium";
  direct.score = 16u;
  r.suspects.push_back(std::move(direct));

  SuspectItem caller{};
  caller.module_filename = L"SkyrimPoE.dll";
  caller.inferred_mod_name = L"SkyrimPoE";
  caller.confidence_level = i18n::ConfidenceLevel::kLow;
  caller.confidence = L"Low";
  caller.score = 9u;
  r.suspects.push_back(std::move(caller));

  r.crash_logger_direct_fault_eligible = true;
  r.crash_logger_direct_fault_module = L"DynamicMagicModificationFramework.dll";
  r.crash_logger_first_actionable_probable_eligible = true;
  r.crash_logger_first_actionable_probable_module = L"DynamicMagicModificationFramework.dll";
  r.crash_logger_first_actionable_probable_depth = 0u;
  r.crash_logger_probable_streak_eligible = true;
  r.crash_logger_probable_streak_module = L"SkyrimPoE.dll";
  r.crash_logger_probable_streak_length = 5u;
  r.crash_logger_probable_streak_start_depth = 7u;

  AnalysisResult::CrashLoggerModReference ref{};
  ref.esp_name = L"SkyrimPoE.esp";
  ref.best_object_type = L"SpellItem*";
  ref.best_location = L"RCX";
  ref.relevance_score = 13u;
  r.crash_logger_object_refs.push_back(std::move(ref));

  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  Require(r.actionable_candidates.size() >= 2u, "both candidates should be present");
  Require(r.actionable_candidates[0].module_filename == L"DynamicMagicModificationFramework.dll",
          "depth-0 direct fault must stay #1 above depth-7 probable streak");
  Require(r.quick_answer.suspect_file == L"DynamicMagicModificationFramework.dll",
          "Quick Answer must lead with the depth-0 direct fault DLL");
}

void TestAsymmetricConflictSelectsActualConflictingPeer()
{
  // When A.esp (object ref) conflicts with B.dll (top actionable_stack,
  // corroborated by a deep Crash Logger frame so B keeps "related" instead of
  // "conflicting"), and a third candidate C.dll ("related") outscores B overall
  // (e.g. C score 8 vs B score 7, so sorted order is [A, C, B]), Quick Answer,
  // summary and [Conflict] recommendation must name B.dll (the actual stack
  // conflict peer with higher stack_weight), not C.dll.
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261129_140000_000.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"ucrtbase.dll";
    r.fault_module_plus_offset = L"ucrtbase.dll+0x1234";
    r.suspects_from_stackwalk = true;

    // B.dll is first visible suspect -> stack weight 5; deep streak -> frame weight 2 (total 7).
    SuspectItem suspectB{};
    suspectB.module_filename = L"RealPeerB.dll";
    suspectB.confidence_level = i18n::ConfidenceLevel::kMedium;
    suspectB.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kMedium);
    suspectB.score = 16u;
    r.suspects.push_back(std::move(suspectB));

    // C.dll is second visible suspect -> stack weight 4; depth-3 first frame -> frame weight 4 (total 8 > 7).
    SuspectItem suspectC{};
    suspectC.module_filename = L"BystanderC.dll";
    suspectC.confidence_level = i18n::ConfidenceLevel::kMedium;
    suspectC.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kMedium);
    suspectC.score = 14u;
    r.suspects.push_back(std::move(suspectC));

    r.crash_logger_first_actionable_probable_eligible = true;
    r.crash_logger_first_actionable_probable_module = L"BystanderC.dll";
    r.crash_logger_first_actionable_probable_depth = 3u;
    r.crash_logger_probable_streak_eligible = true;
    r.crash_logger_probable_streak_module = L"RealPeerB.dll";
    r.crash_logger_probable_streak_length = 2u;
    r.crash_logger_probable_streak_start_depth = 6u;

    AnalysisResult::CrashLoggerModReference refA{};
    refA.esp_name = L"ConflictA.esp";
    refA.best_object_type = L"Character*";
    refA.best_location = L"RCX";
    refA.relevance_score = 14u;
    r.crash_logger_object_refs.push_back(std::move(refA));

    BuildEvidenceAndSummary(r, lang);
    Require(r.actionable_candidates.size() == 3u, "all three candidates should be present");
    Require(r.actionable_candidates[0].plugin_name == L"ConflictA.esp" &&
              r.actionable_candidates[0].status_id == "conflicting",
            "ConflictA.esp must be the conflicting top candidate");
    Require(r.actionable_candidates[1].module_filename == L"BystanderC.dll" &&
              r.actionable_candidates[2].module_filename == L"RealPeerB.dll",
            "sorted order puts BystanderC.dll at [1] and RealPeerB.dll at [2]");
    Require(Contains(r.quick_answer.why_not_certain, L"RealPeerB.dll") &&
              !Contains(r.quick_answer.why_not_certain, L"BystanderC.dll"),
            "Quick Answer conflict must name RealPeerB.dll, not BystanderC.dll");
    Require(Contains(r.summary_sentence, L"RealPeerB.dll") &&
              !Contains(r.summary_sentence, L"BystanderC.dll"),
            "summary sentence conflict must name RealPeerB.dll, not BystanderC.dll");
    bool sawConflictRecWithB = false;
    for (const auto& rec : r.recommendations) {
      if (Contains(rec, L"[Conflict]") || Contains(rec, L"[충돌]")) {
        Require(!Contains(rec, L"BystanderC.dll"), "conflict recommendation must not name BystanderC.dll");
        if (Contains(rec, L"RealPeerB.dll")) {
          sawConflictRecWithB = true;
        }
      }
    }
    Require(sawConflictRecWithB, "conflict recommendation must name RealPeerB.dll");
  }
}

void TestLocationRefsDoNotExhaustMaxObjectRefSlots()
{
  // Three location-context refs in slots 0..2 must not prevent a real
  // non-location object ref at index 3 from becoming an actionable candidate.
  AnalysisResult r{};
  r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261129_141000_000.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = L"SkyrimSE.exe";
  r.fault_module_plus_offset = L"SkyrimSE.exe+0x1234";

  for (const auto& pair : std::vector<std::pair<std::wstring, std::wstring>>{
         { L"Loc1.esp", L"BGSLocation*" },
         { L"Loc2.esp", L"TESObjectCELL*" },
         { L"Loc3.esp", L"TESRegion*" },
         { L"FourthMod.esp", L"Character*" },
       }) {
    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = pair.first;
    ref.best_object_type = pair.second;
    ref.best_location = L"RCX";
    ref.relevance_score = 13u;
    r.crash_logger_object_refs.push_back(std::move(ref));
  }

  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  Require(r.actionable_candidates.size() == 1u &&
            r.actionable_candidates[0].plugin_name == L"FourthMod.esp",
          "non-location ref at index 3 must still enter actionable_candidates");
}

void TestDeepOuterLoopFrameDoesNotBeatDirectRegisterObjectRef()
{
  // Mirrors a real BSParabolicCullingProcess overflow crash: 14+ game frames above
  // an outer main-loop hook (CrashLogger depth 20, dump stackwalk depth 32, Low)
  // while RSI directly holds a BSTriShape* owned by a VFX plugin.
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261130_060119_366.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"SkyrimSE.exe";
    r.fault_module_plus_offset = L"SkyrimSE.exe+0xe28936";
    r.suspects_from_stackwalk = true;

    SuspectItem outerHook{};
    outerHook.module_filename = L"OuterMainHook.dll";
    outerHook.inferred_mod_name = L"OuterMainHook";
    outerHook.confidence_level = i18n::ConfidenceLevel::kLow;
    outerHook.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kLow);
    outerHook.score = 1u;
    outerHook.first_depth = 32u;
    r.suspects.push_back(std::move(outerHook));

    // Even if a caller populates depth > 10 with eligible=true, frame signals must ignore it.
    r.crash_logger_first_actionable_probable_eligible = true;
    r.crash_logger_first_actionable_probable_module = L"OuterMainHook.dll";
    r.crash_logger_first_actionable_probable_depth = 20u;

    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"VfxBurst.esp";
    ref.best_object_type = L"BSTriShape*";
    ref.best_location = L"RSI";
    ref.relevance_score = 11u;
    r.crash_logger_object_refs.push_back(std::move(ref));

    BuildEvidenceAndSummary(r, lang);
    Require(r.actionable_candidates.size() >= 2u, "both object ref and deep stack clue present");
    Require(r.actionable_candidates[0].plugin_name == L"VfxBurst.esp",
            "direct-register BSTriShape* object ref must outrank depth-32 outer-loop hook");
    Require(r.quick_answer.suspect_file == L"VfxBurst.esp",
            "Quick Answer must point to VfxBurst.esp, not the depth-32 outer-loop hook");
    Require(r.quick_answer.likelihood == "low",
            "isolated object ref stays Low confidence");
    Require(r.quick_answer.action == (lang == i18n::Language::kEnglish
      ? L"Check VfxBurst.esp for conflicts, missing masters, or patches first. Disabling a plugin mid-playthrough can "
        L"break your load order or save, so if this keeps happening, share this report when asking for help."
      : L"VfxBurst.esp 관련 충돌이나 선행 모드·패치 누락을 먼저 확인하세요. 플러그인을 함부로 끄면 모드 배열이나 "
        L"세이브가 꼬일 수 있으니, 같은 문제가 반복되면 이 리포트를 공유해 확인해 보세요."),
      "the ESP action covers conflicts, dependencies, and save safety");
    RequireNoDisableInstructions(r.quick_answer.action);
  }
}

void TestPassThroughInputHookChainDoesNotOutrankDirectRegisterSpellItem()
{
  // Mirrors a real MagicCaster::FinishCast crash in SkyrimSE.exe above a chain
  // of input-event pass-through hooks (depth 7, 8, 9; Low confidence) while
  // RSI directly holds the crashing SpellItem* from a plugin.
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261130_084648_716.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"SkyrimSE.exe";
    r.fault_module_plus_offset = L"SkyrimSE.exe+0x146110";
    r.suspects_from_stackwalk = true;

    const auto makeHook = [&](std::wstring dll, std::size_t depth) {
      SuspectItem s{};
      s.module_filename = std::move(dll);
      s.confidence_level = i18n::ConfidenceLevel::kLow;
      s.confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kLow);
      s.score = 2u;
      s.first_depth = depth;
      return s;
    };
    r.suspects.push_back(makeHook(L"AltTabFix.dll", 7u));
    r.suspects.push_back(makeHook(L"BetterGrabbing.dll", 8u));
    r.suspects.push_back(makeHook(L"ImmersiveEquipmentDisplays.dll", 9u));

    r.crash_logger_first_actionable_probable_eligible = true;
    r.crash_logger_first_actionable_probable_module = L"AltTabFix.dll";
    r.crash_logger_first_actionable_probable_depth = 7u;

    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"SpellMod.esp";
    ref.best_object_type = L"SpellItem*";
    ref.best_location = L"RSI";
    ref.relevance_score = 14u;
    r.crash_logger_object_refs.push_back(std::move(ref));

    BuildEvidenceAndSummary(r, lang);
    Require(!r.actionable_candidates.empty(), "candidates present");
    Require(r.actionable_candidates[0].plugin_name == L"SpellMod.esp",
            "direct-register SpellItem* must outrank depth-7..9 Low input-hook chain");
    Require(r.quick_answer.suspect_file == L"SpellMod.esp",
            "Quick Answer must name SpellMod.esp, not depth-7 AltTabFix.dll");
    Require(r.quick_answer.likelihood == "low",
            "isolated object ref keeps Low likelihood");
  }

  // Stack-only reference_clue alignment: Quick Answer, Summary and Recommendations
  // must all name the same #1 candidate even when a deeper raw suspect had higher raw score.
  {
    AnalysisResult r{};
    r.dump_path = L"C:\\out\\SkyrimDiag_Crash_20261130_090000_000.dmp";
    r.exc_code = 0xC0000005u;
    r.fault_module_filename = L"SkyrimSE.exe";
    r.fault_module_plus_offset = L"SkyrimSE.exe+0x1234";
    r.suspects_from_stackwalk = true;

    SuspectItem deepMulti{};
    deepMulti.module_filename = L"DeepMulti.dll";
    deepMulti.confidence_level = i18n::ConfidenceLevel::kLow;
    deepMulti.confidence = L"Low";
    deepMulti.score = 4u;
    deepMulti.first_depth = 12u;
    r.suspects.push_back(std::move(deepMulti));

    SuspectItem midSingle{};
    midSingle.module_filename = L"MidSingle.dll";
    midSingle.confidence_level = i18n::ConfidenceLevel::kLow;
    midSingle.confidence = L"Low";
    midSingle.score = 2u;
    midSingle.first_depth = 7u;
    r.suspects.push_back(std::move(midSingle));

    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    Require(!r.actionable_candidates.empty() && r.actionable_candidates[0].module_filename == L"MidSingle.dll",
            "MidSingle.dll (weight 2) outranks DeepMulti.dll (weight 1)");
    Require(r.quick_answer.suspect_file == L"MidSingle.dll",
            "Quick Answer must match #1 stack-only reference_clue candidate");
    Require(Contains(r.summary_sentence, L"MidSingle.dll"),
            "Summary must match #1 stack-only reference_clue candidate");
  }
}

}  // namespace

// A null call has no fault module, so the quick answer and the summary name the
// stack suspect. They take the grade of its actionable candidate, as every
// other branch does, and the report's suspect line shows the same grade
// (v0.2.82-rc1 SkyrimPoE.dll crash, 2026-12-02: the quick answer said High,
// the candidate list Medium).
void TestNullCallSuspectTakesTheCandidateGrade()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261202_174241_102.dmp";
    r.exc_code = 0xC0000005u;
    r.exc_addr = 0u;
    r.fault_instruction.verdict = "null_jump";
    r.crash_logger_first_actionable_probable_eligible = true;
    r.crash_logger_first_actionable_probable_module = L"NullCaller.dll";
    r.crash_logger_first_actionable_probable_depth = 1u;
    r.suspects_from_stackwalk = true;
    r.stackwalk_primary_frames = { L"0x0", L"NullCaller.dll+0x1d0d29", L"NullCaller.dll+0x1d28e2",
                                   L"SkyrimSE.exe+0x63ead5" };
    SuspectItem caller{};
    caller.module_filename = L"NullCaller.dll";
    caller.inferred_mod_name = L"Null Caller";
    caller.score = 32u;
    caller.confidence_level = i18n::ConfidenceLevel::kHigh;
    caller.confidence = i18n::ConfidenceText(lang, caller.confidence_level);
    r.suspects.push_back(caller);

    BuildEvidenceAndSummary(r, lang);

    Require(!r.actionable_candidates.empty() && r.actionable_candidates[0].module_filename == L"NullCaller.dll" &&
              r.actionable_candidates[0].confidence_level == i18n::ConfidenceLevel::kMedium,
      "the same stack read twice is a Medium candidate");
    Require(r.suspects[0].confidence_level == i18n::ConfidenceLevel::kHigh, "the suspect keeps its stack grade");
    Require(r.quick_answer.case_id == "suspect" && r.quick_answer.suspect_file == L"NullCaller.dll",
      "the quick answer names the caller");
    Require(r.quick_answer.likelihood == "medium", "at the candidate's grade");
    // Not "it crashed in another file". The frame under the null address is
    // the caller, or its caller when the code it called tail-jumped to null
    // (ADR-0019), so the doubt says both; a decoded call proves the call.
    const std::wstring frameDoubt = en ? L"This mod's code was at the top of the call stack when the game went to an empty"
                                       : L"빈(null) 함수 포인터로 넘어갈 때 콜스택 맨 위에 이 모드의 코드가 있었지만";
    const std::wstring callDoubt = en ? L"This mod's code called an empty (null) function pointer."
                                      : L"이 모드의 코드가 비어 있는(null) 함수 포인터를 불러 튕겼습니다.";
    Require(Contains(r.quick_answer.why_not_certain, frameDoubt), "the frame under the null address");

    auto decoded = r;
    decoded.fault_instruction.call_site = L"NullCaller.dll+0x1d0d22";
    Require(Contains(BuildQuickAnswer(decoded, lang, CrashContext(en, L"")).why_not_certain, callDoubt),
      "the decoded call names the caller");
    // Another module under the null address, or a first frame that is not the
    // fault address, keeps the other-file doubt.
    auto elsewhere = r;
    elsewhere.stackwalk_primary_frames[1] = L"OtherHook.dll+0x10";
    auto notFault = r;
    notFault.stackwalk_primary_frames[0] = L"0x7ff612340000";
    for (const auto* other : { &elsewhere, &notFault }) {
      const auto why = BuildQuickAnswer(*other, lang, CrashContext(en, L"")).why_not_certain;
      Require(!Contains(why, frameDoubt) && !Contains(why, callDoubt), "only the module right under the null address");
    }
    Require(Contains(r.summary_sentence, en ? L"(Confidence: Medium)" : L"(신뢰도: 중간)") &&
              !Contains(r.summary_sentence, en ? L"(Confidence: High)" : L"(신뢰도: 높음)"),
      "the summary sentence agrees");

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
    const std::string line = en ? "- [Medium] NullCaller.dll (Null Caller) score=32 (callstack alone: High)"
                                : "- [중간] NullCaller.dll (Null Caller) score=32 (콜스택만 보면 높음)";
    Require(report.find(line) != std::string::npos, "the report's suspect line agrees");
  }
}

// A real null call in the game named Engine Fixes in the quick answer and
// Animation Queue Fix in the ranking. Neither was in the complete walk.
void TestGameOnlyNullCallKeepsPointerScanAsContext()
{
  for (const auto lang : kLanguages) {
    AnalysisResult base{};
    base.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261214_231919_020.dmp";
    base.exc_code = 0xC0000005u;
    base.exc_addr = 0;
    base.fault_instruction.verdict = "null_jump";
    base.exc_tid = base.stackwalk_primary_tid = 42;
    base.stackwalk_reached_thread_start = true;
    base.stackwalk_primary_modules = { L"", L"SkyrimSE.exe", L"SkyrimSE.exe", L"KERNEL32.DLL", L"ntdll.dll" };
    base.stackwalk_primary_frames = { L"0x0", L"SkyrimSE.exe+0x9a1b04", L"SkyrimSE.exe+0x1448ee3" };
    for (auto file : { L"EngineFixes.dll", L"AnimationQueueFix.dll" }) {
      SuspectItem item{};
      item.module_filename = file;
      item.confidence_level = i18n::ConfidenceLevel::kLow;
      item.confidence = i18n::ConfidenceText(lang, item.confidence_level);
      item.score = base.suspects.empty() ? 35 : 2;
      base.suspects.push_back(item);
    }
    skydiag::dump_tool::SignatureMatch sig{};
    sig.id = "ACCESS_VIOLATION_NULL";
    sig.scope = "mechanism";
    sig.recommendations = { L"Reinstall the top suspect" };
    base.signature_match = sig;
    auto result = base;
    for (int pass = 0; pass < 2; ++pass) {
      BuildEvidenceAndSummary(result, lang);
      Require(result.quick_answer.suspect_file.empty() && result.suspects.empty() &&
                result.actionable_candidates.empty(), "a null IP does not make stale addresses into suspects");
      Require(result.quick_answer.kind == "crash" && !result.quick_answer.how_it_crashed.empty(),
        "preserve the crash mechanism");
      Require(std::any_of(result.evidence.begin(), result.evidence.end(), [](const auto& row) {
        return Contains(row.details, L"EngineFixes.dll") && Contains(row.details, L"AnimationQueueFix.dll");
      }), "the raw observations remain in evidence after a rebuild");
      Require(std::none_of(result.recommendations.begin(), result.recommendations.end(), [](const auto& text) {
        return Contains(text, L"Reinstall the top suspect") || Contains(text, L"AnimationQueueFix.dll");
      }), "do not recommend reinstalling a suspect that was not established");
    }
    auto object = base;
    AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"SomeMod.esp";
    ref.best_object_type = L"Character*";
    ref.best_location = L"RCX";
    ref.relevance_score = 10;
    object.crash_logger_object_refs.push_back(ref);
    BuildEvidenceAndSummary(object, lang);
    Require(object.quick_answer.suspect_file.empty() && object.suspects.empty() &&
              object.actionable_candidates.size() == 1 && object.actionable_candidates[0].plugin_name == ref.esp_name,
      "an unrelated ESP clue must survive without promoting scan-only DLLs");
    // Memory pressure is no lead: a candidate that is left goes first.
    const auto withFullCommit = [&](AnalysisResult r) {
      r.memory.has_system = true;
      r.memory.commit_limit_bytes = 100ull << 30;
      r.memory.commit_used_bytes = 98ull << 30;
      BuildEvidenceAndSummary(r, lang);
      return r.quick_answer;
    };
    const auto kept = withFullCommit(object);
    Require(kept.context_note == object.quick_answer.context_note && kept.action == object.quick_answer.action,
      "memory advice must not go before a candidate to check");
    Require(Contains(withFullCommit(base).context_note, L"98%"), "with no candidate the same dump gets the memory note");
    auto resource = base;
    resource.suspects[1].inferred_mod_name = L"Animation Queue Fix";
    skydiag::dump_tool::ResourceRow hit{};
    hit.t_ms = 5000;
    hit.kind = L"nif";
    hit.path = L"meshes\\sample.nif";
    hit.providers = { resource.suspects[1].inferred_mod_name };
    resource.resources.push_back(hit);
    BuildEvidenceAndSummary(resource, lang);
    Require(resource.quick_answer.suspect_file.empty() && resource.suspects.empty() &&
              resource.actionable_candidates.empty(), "a nearby resource provider is not execution evidence");
    const auto checkKept = [&](AnalysisResult r, const char* message) {
      BuildEvidenceAndSummary(r, lang);
      Require(!r.suspects.empty() && r.null_jump_scan_context.empty(), message);
    };
    auto cut = base;
    cut.stackwalk_reached_thread_start = false;
    checkKept(cut, "a partial walk cannot rule out plugin frames");
    auto other = base;
    other.stackwalk_primary_tid++;
    checkKept(other, "a walk from another thread is not sufficient");
    // ADR-0050: a mod's hook code the walk went through is some mod's, but
    // the addresses left on the stack do not say whose.
    auto hook = base;
    hook.stackwalk_primary_modules = { L"", L"SkyrimSE.exe", L"", L"SkyrimSE.exe", L"KERNEL32.DLL", L"ntdll.dll" };
    hook.stackwalk_primary_pcs = { 0, 0x7FF6000001000ull, 0x277E93A4012ull, 0x7FF6000002000ull, 0x7FFA000001000ull,
      0x7FFB000001000ull };
    BuildEvidenceAndSummary(hook, lang);
    Require(hook.suspects.empty() && hook.quick_answer.suspect_file.empty() && hook.actionable_candidates.empty(),
      "hook code of an unknown mod makes no stale address a suspect");
    Require(std::any_of(hook.evidence.begin(), hook.evidence.end(), [&](const auto& row) {
      return Contains(row.details, lang == i18n::Language::kEnglish ? L"Frame 3 of the call stack (0x277e93a4012)"
                                                                    : L"콜스택의 3번째 프레임(0x277e93a4012)");
    }), "the evidence says that a mod's hook is on the call stack");
    // The mods below a console command's function handed it on. One above it
    // is on the command's own path.
    auto command = hook;
    command.console_command = { "CenterOnCell", "COC" };
    command.console_command_frame = 3;
    command.console_command_passers = { L"CCExtender.dll" };
    command.stackwalk_primary_modules = { L"", L"SkyrimSE.exe", L"", L"SkyrimSE.exe", L"CCExtender.dll", L"ntdll.dll" };
    BuildEvidenceAndSummary(command, lang);
    Require(command.suspects.empty() && command.quick_answer.suspect_file.empty() &&
              command.actionable_candidates.empty() && command.null_jump_scan_context.size() == 2,
      "a mod that hooked the console does not bring the stale addresses back");
    auto onThePath = base;
    onThePath.console_command = { "CenterOnCell", "COC" };
    onThePath.console_command_frame = 3;
    onThePath.stackwalk_primary_modules = { L"", L"SkyrimSE.exe", L"WorldHook.dll", L"SkyrimSE.exe", L"ntdll.dll" };
    checkKept(onThePath, "a mod between the crash and the command's function");
    auto hookFirst = base;
    hookFirst.stackwalk_primary_modules[1].clear();
    checkKept(hookFirst, "a null call from hook code itself is some mod's");
    auto plugin = base;
    plugin.stackwalk_primary_modules[1] = L"RealCaller.dll";
    checkKept(plugin, "a real plugin caller must stay visible");
    auto decoded = base;
    decoded.fault_instruction.call_site = L"EngineFixes.dll+0x123";
    checkKept(decoded, "a decoded plugin call is independent evidence");
    result.crash_logger_first_actionable_probable_eligible = true;
    result.crash_logger_first_actionable_probable_module = L"AnimationQueueFix.dll";
    result.crash_logger_first_actionable_probable_depth = 1;
    BuildEvidenceAndSummary(result, lang);
    Require(result.suspects.size() == 1 && result.quick_answer.suspect_file == L"AnimationQueueFix.dll",
      "only the independently backed DLL is promoted on rebuild");
    BuildEvidenceAndSummary(result, lang);
    Require(result.suspects.size() == 1 && result.null_jump_scan_context.size() == 1,
      "a second rebuild keeps both observations without duplicates");
  }
}

// ADR-0050: a crash or freeze while the game carries out a console command
// says which one, whatever else the answer names.
void TestConsoleCommandOnTheCallStackIsNamed()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring note = en
      ? L"The game was carrying out the console command CenterOnCell (COC), typed in the console or run by a mod."
      : L"게임이 콘솔의 CenterOnCell(COC) 명령을 처리하던 중이었습니다. 콘솔에 직접 입력했거나 모드가 대신 실행한 "
        L"명령입니다.";
    for (const bool freeze : { false, true }) {
      AnalysisResult r{};
      r.dump_path = freeze ? L"C:\\Logs\\SkyrimDiag_Hang_20261211_090539_330.dmp"
                           : L"C:\\Logs\\SkyrimDiag_Crash_20261223_005328_342.dmp";
      if (!freeze) {
        r.exc_code = 0xC0000005u;
        r.exc_addr = 0x7FF600001000ull;
        r.fault_module_filename = L"SkyrimSE.exe";
      }
      auto plain = r;
      BuildEvidenceAndSummary(plain, lang);
      Require(!Contains(plain.quick_answer.context_note, L"CenterOnCell"), "no command: nothing about one");
      r.console_command = { "CenterOnCell", "COC" };
      r.console_command_frame = 3;
      BuildEvidenceAndSummary(r, lang);
      Require(r.quick_answer.context_note.starts_with(note), "the quick answer names the command");
      Require(r.quick_answer.headline == plain.quick_answer.headline && r.quick_answer.action == plain.quick_answer.action,
        "it explains and points at no mod");
      Require(std::any_of(r.evidence.begin(), r.evidence.end(), [&](const auto& row) {
        return row.title == (en ? L"During a console command" : L"콘솔 명령을 처리하던 중") && row.details.starts_with(note);
      }), "and so does the evidence");
      const auto summary =
        skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
      Require(summary["console_command"]["name"] == "CenterOnCell" && summary["console_command"]["alias"] == "COC" &&
                summary["console_command"]["module"] == "" && summary["console_command"]["passed_through"].empty(),
        "the summary JSON has both names");
      r.console_command_passers = { L"CCExtender.dll", L"LexiconSKSE.dll" };
      BuildEvidenceAndSummary(r, lang);
      Require(r.quick_answer.suspect_file.empty() &&
                std::any_of(r.evidence.begin(), r.evidence.end(), [&](const auto& row) {
                  return Contains(row.details, en ? L"passed through CCExtender.dll, LexiconSKSE.dll."
                                                  : L"CCExtender.dll, LexiconSKSE.dll을(를) 거쳤습니다.") &&
                         Contains(row.details, en ? L"After that the game itself was carrying it out"
                                                  : L"그 뒤로는 게임이 명령을 처리하던 중");
                }),
        "the mods it passed through are told, not suspected");
      r.console_command.alias.clear();
      BuildEvidenceAndSummary(r, lang);
      Require(Contains(r.quick_answer.context_note, en ? L"command CenterOnCell, typed" : L"콘솔의 CenterOnCell 명령을"),
        "a command without a short name");
      r.console_command = {};
      BuildEvidenceAndSummary(r, lang);
      Require(r.quick_answer.context_note.starts_with(en
        ? L"The game was carrying out a console command, typed in the console or run by a mod."
        : L"게임이 콘솔 명령을 처리하던 중이었습니다. 콘솔에 직접 입력했거나 모드가 대신 실행한 명령입니다."),
        "a command without a name");
      Require(std::any_of(r.evidence.begin(), r.evidence.end(), [&](const auto& row) {
        return Contains(row.details, en ? L"After that other code was carrying it out" : L"그 뒤로는 다른 코드가 명령을 처리하던 중");
      }), "without an owner either, so the evidence does not say who carried it out");
    }
  }
}

// ADR-0050: a command that a mod added. The mod's own function was running it,
// so it is the suspect even when it is on the list of mods that hook the game
// in many places (2026-12-27, "smp reset").
void TestCrashInAModsConsoleCommandNamesThatMod()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261227_155223_167.dmp";
    r.exc_code = 0xC0000005u;
    r.exc_addr = 0x7FF900001032ull;
    r.fault_module_filename = L"hdtsmp64.dll";
    r.suspects_from_stackwalk = true;
    SuspectItem smp{};
    smp.module_filename = L"hdtsmp64.dll";
    smp.inferred_mod_name = L"FSMP";
    smp.confidence_level = i18n::ConfidenceLevel::kHigh;
    smp.confidence = i18n::ConfidenceText(lang, smp.confidence_level);
    smp.score = 40;
    smp.first_depth = 0;
    r.suspects = { smp };

    auto hooked = r;
    BuildEvidenceAndSummary(hooked, lang);
    Require(hooked.quick_answer.case_id == "hook_framework" && hooked.actionable_candidates.empty(),
      "outside a command of its own it can be a bystander");

    r.console_command_frame = 8;
    r.console_command_module = L"hdtsmp64.dll";
    r.console_command_passers = { L"ConsoleUtilSSE.dll", L"OpenPapyrus.dll" };
    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.suspect_file == L"hdtsmp64.dll" && r.quick_answer.suspect_mod == L"FSMP" &&
              r.quick_answer.case_id != "hook_framework",
      "the mod that has the command is the suspect");
    Require(r.actionable_candidates.size() == 1u && r.actionable_candidates[0].module_filename == L"hdtsmp64.dll",
      "and the only candidate");
    Require(!Contains(r.summary_sentence, en ? L"known hook framework" : L"알려진 훅 프레임워크"),
      "the summary does not call it a hook framework");
    Require(std::none_of(r.recommendations.begin(), r.recommendations.end(), [&](const auto& text) {
      return Contains(text, en ? L"[Hook framework]" : L"[훅 프레임워크]");
    }), "nor do the recommendations");
    const std::wstring note = en
      ? L"The game was running a console command of FSMP (hdtsmp64.dll), typed in the console or run by a mod."
      : L"게임이 FSMP (hdtsmp64.dll)의 콘솔 명령을 실행하던 중이었습니다. 콘솔에 직접 입력했거나 모드가 대신 실행한 "
        L"명령입니다.";
    Require(r.quick_answer.context_note.starts_with(note), "the quick answer tells whose command it was");
    Require(std::any_of(r.evidence.begin(), r.evidence.end(), [&](const auto& row) {
      return row.details.starts_with(note) &&
             Contains(row.details, en ? L"ConsoleUtilSSE.dll, OpenPapyrus.dll." : L"ConsoleUtilSSE.dll, OpenPapyrus.dll을(를) 거쳤습니다.") &&
             Contains(row.details, en ? L"After that hdtsmp64.dll was carrying it out" : L"그 뒤로는 hdtsmp64.dll이(가) 명령을 처리하던 중");
    }), "the evidence tells who handed it on, and to whom");
    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
    Require(summary["console_command"]["name"] == "" && summary["console_command"]["module"] == "hdtsmp64.dll",
      "the summary JSON has the mod");
  }
}

// A suspect from the stack scan alone is "only seen nearby" at Low. When a
// Crash Logger frame backs it, its candidate is Medium: the quick answer says
// Medium and no longer calls it a weak clue seen in memory.
void TestScanSuspectBackedByAFrameIsNoNearbyClue()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const std::wstring nearby = en ? L"only seen nearby in memory" : L"메모리 근처에서 보였을 뿐";
    for (const bool withFrame : { true, false }) {
      AnalysisResult r{};
      r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261202_174241_102.dmp";
      r.exc_code = 0xC0000005u;
      r.exc_addr = 0u;
      r.fault_instruction.verdict = "null_jump";
      if (withFrame) {
        r.crash_logger_first_actionable_probable_eligible = true;
        r.crash_logger_first_actionable_probable_module = L"ScanCaller.dll";
        r.crash_logger_first_actionable_probable_depth = 1u;
      }
      r.suspects_from_stackwalk = false;
      SuspectItem scanned{};
      scanned.module_filename = L"ScanCaller.dll";
      scanned.inferred_mod_name = L"Scan Caller";
      scanned.score = 3u;
      scanned.confidence_level = i18n::ConfidenceLevel::kLow;
      scanned.confidence = i18n::ConfidenceText(lang, scanned.confidence_level);
      r.suspects.push_back(scanned);

      BuildEvidenceAndSummary(r, lang);

      const auto* candidate = r.actionable_candidates.empty() ? nullptr : &r.actionable_candidates[0];
      Require(candidate && candidate->module_filename == L"ScanCaller.dll", "the scanned module is the candidate");
      if (withFrame) {
        Require(candidate->confidence_level == i18n::ConfidenceLevel::kMedium, "the frame makes it Medium");
        Require(r.quick_answer.likelihood == "medium", "the quick answer takes it");
        Require(!r.quick_answer.why_not_certain.empty() && !Contains(r.quick_answer.why_not_certain, nearby),
          "a frame-backed clue is not only seen nearby");
      } else {
        Require(candidate->confidence_level == i18n::ConfidenceLevel::kLow, "the scan alone stays Low");
        Require(r.quick_answer.likelihood == "low", "the quick answer keeps Low");
        Require(Contains(r.quick_answer.why_not_certain, nearby), "the scan alone is only seen nearby");
        // A decoded call from that module is more than a slot seen in memory.
        auto decoded = r;
        decoded.fault_instruction.call_site = L"ScanCaller.dll+0x66bac";
        const auto qa = BuildQuickAnswer(decoded, lang, CrashContext(en, L""));
        Require(qa.likelihood == "low" && !Contains(qa.why_not_certain, nearby) &&
                  Contains(qa.why_not_certain, en ? L"This mod's code called an empty (null) function pointer."
                                                  : L"이 모드의 코드가 비어 있는(null) 함수 포인터를 불러 튕겼습니다."),
          "the decoded call says what the module did");
      }
    }
  }
}

void TestCrashLoggerAutomaticFreezeExceptionAnswer()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult result{};
    result.dump_path = L"SkyrimDiag_Crash_20970713_120020_001.dmp";
    result.exc_code = 0xC0000005u;
    result.is_second_fault_capture = true;
    result.crash_logger_freeze_dump_exception = true;
    BuildEvidenceAndSummary(result, lang);
    Require(!result.is_crash_like && result.is_snapshot_like, "a Crash Logger probe is a non-crash snapshot");
    Require(result.quick_answer.case_id == "crash_logger_freeze_dump_exception" &&
      Contains(result.summary_sentence, result.quick_answer.headline) &&
      Contains(result.quick_answer.headline, en ? L"automatic freeze dump" : L"자동 프리징 덤프") &&
      Contains(result.quick_answer.headline, en ? L"most likely" : L"가능성이 큽니다") &&
      Contains(result.quick_answer.action, en ? L"may have been frozen" : L"멈춰 있었을 수 있습니다") &&
      result.recommendations.empty(), "the probe answer must explain the capture without blaming a mod");
  }
}

void TestCrashLoggerFreezeExceptionWithSecondFault()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult result{};
    result.dump_path = L"SkyrimDiag_Crash_20970713_120020_001.dmp";
    result.exc_code = 0xC0000005u;
    result.crash_logger_freeze_dump_exception = true;
    auto& second = result.incident_second_fault.emplace();
    second.address = 0x140001001u;
    second.tid = 1234u;
    second.dump_filename = "SecondFault.dmp";
    second.dump_present = true;
    BuildEvidenceAndSummary(result, lang);
    Require(result.is_snapshot_like && result.second_fault_lead && result.quick_answer.case_id == "second_fault_crash" &&
      Contains(result.quick_answer.action, L"SecondFault.dmp"), "the game-ending crash's dump leads the quick answer");
    Require(!result.evidence.empty() && Contains(result.evidence.front().details, L"SecondFault.dmp") &&
      !result.recommendations.empty() && Contains(result.recommendations.front(), L"SecondFault.dmp") &&
      Contains(result.summary_sentence, en ? L"automatic freeze dump" : L"자동 프리징 덤프"),
      "the freeze probe and the separate crash both remain in the report");

    second.dump_filename.clear();
    second.dump_present = false;
    second.reason = "hold_expired";
    BuildEvidenceAndSummary(result, lang);
    Require(!result.second_fault_lead && result.quick_answer.case_id == "crash_logger_freeze_dump_exception" &&
      !result.evidence.empty() && !result.recommendations.empty() &&
      Contains(result.recommendations.back(), en ? L"No dump was saved" : L"덤프는 남기지 못했습니다"),
      "a second fault without a dump remains visible without taking over the quick answer");
  }
}

// ADR-0045, field case 2026-12-09 13:30: Crash Logger 1.29.0 faulted in its
// own code on a worker of its automatic freeze dump, then ended the game.
void TestCrashLoggerFreezeDumpFaultAnswer()
{
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult result{};
    result.dump_path = L"SkyrimDiag_Crash_20261209_133054_290.dmp";
    result.exc_code = 0xC0000005u;
    result.exc_tid = 25280u;
    result.fault_module_filename = L"CrashLogger.dll";
    result.fault_module_offset = 0x98195u;
    result.crash_logger_freeze_dump_fault = true;
    // A mod its stack scan picked up names nothing here.
    result.actionable_candidates.push_back(Candidate(
      "cross_validated", i18n::ConfidenceLevel::kHigh, L"ExampleMod.dll", L"Example Mod",
      { "actionable_stack", "crash_logger_frame" }));
    BuildEvidenceAndSummary(result, lang);
    Require(result.is_crash_like && result.quick_answer.case_id == "crash_logger_freeze_dump_fault" &&
      result.quick_answer.kind == "crash", "Crash Logger's own fault is a crash with its own answer");
    Require(result.actionable_candidates.empty() && result.suspects.empty() && !result.suspects_from_stackwalk &&
      result.recommendations.size() == 2u &&
      result.recommendations.front().rfind(en ? L"[Known cause] " : L"[알려진 원인] ", 0) == 0,
      "no mod is named, and what to do with Crash Logger leads the recommendations");
    Require(!result.evidence.empty() && result.evidence.front().confidence_level == i18n::ConfidenceLevel::kHigh &&
      Contains(result.evidence.front().title, en ? L"Crash Logger's own thread" : L"Crash Logger 자기 스레드"),
      "the first evidence is what the answer rests on");

    // As a second-fault dump: marked once in the quick answer, and the
    // summary says what it is once.
    AnalysisResult second{};
    second.dump_path = L"SkyrimDiag_SecondFault_20261209_133054_290.dmp";
    second.exc_code = 0xC0000005u;
    second.exc_tid = 25280u;
    second.fault_module_filename = L"CrashLogger.dll";
    second.is_second_fault_capture = true;
    second.crash_logger_freeze_dump_fault = true;
    BuildEvidenceAndSummary(second, lang);
    const std::wstring note = en ? L"separate dump of an exception" : L"보조 덤프입니다";
    const auto count = [](const std::wstring& text, const std::wstring& part) {
      std::size_t n = 0;
      for (auto at = text.find(part); at != std::wstring::npos; at = text.find(part, at + part.size())) {
        ++n;
      }
      return n;
    };
    Require(second.quick_answer.case_id == "crash_logger_freeze_dump_fault" &&
      count(second.quick_answer.headline, note) == 1u && count(second.summary_sentence, note) <= 1u,
      "a second-fault dump of Crash Logger's own fault is marked, and its summary not twice");
    Require(Contains(result.quick_answer.headline, en ? L"automatic freeze dump" : L"자동 프리징 덤프") &&
      Contains(result.quick_answer.action, L"Enable Freeze Detection = false") &&
      result.summary_sentence == result.quick_answer.headline + L" " + result.quick_answer.action,
      "the answer and the summary say it was Crash Logger's own fault and what to do");
    bool interpretation = false;
    for (const auto& line : result.recommendations) {
      Require(!Contains(line, en ? L"probing memory" : L"메모리를 조사하다"),
        "no secondary-fault reading of a fault on Crash Logger's own thread");
      interpretation = interpretation || Contains(line, en ? L"Crash Logger's own fault" : L"Crash Logger 자체의 오류");
    }
    Require(interpretation, "the interpretation names Crash Logger's own fault");
  }
}

namespace {

void TestTroubleshootingStepsDoNotDisableCandidates()
{
  using skydiag::dump_tool::TroubleshootingGuideDatabase;
  using skydiag::dump_tool::TroubleshootingMatchInput;
  struct Fixture
  {
    TroubleshootingMatchInput input;
    std::wstring_view titleEn;
    std::wstring_view titleKo;
    const char* id;
  };
  const Fixture fixtures[] = {
    { { .exc_code = 0xC0000005u }, L"Access Violation", L"접근 위반", "ACCESS_VIOLATION" },
    { { .is_hang = true }, L"Freeze / Infinite Loading", L"프리징 / 무한 로딩", "FREEZE_HANG" },
    { { .exc_code = 0xC0000005u, .is_loading = true }, L"Crash During Loading", L"로딩 중 크래시", "LOADING_CRASH" },
    { { .exc_code = 0xC0000005u, .signature_id = "D6DDDA_1597_AV" }, L"D6DDDA", L"D6DDDA", "D6DDDA_1597_AV" },
  };
  const std::wstring_view oldInstructions[] = {
    L"Disable", L"disable", L"비활성화하세요", L"비활성화해", L"비활성화 후", L"하나씩 끄", L"하나씩 꺼",
  };
  TroubleshootingGuideDatabase db;
  Require(db.LoadFromJson(std::filesystem::path(__FILE__).parent_path().parent_path() / "dump_tool" / "data" /
                          "troubleshooting_guides.json"),
    "the bundled troubleshooting guides load");

  std::size_t violations = 0;
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const auto& fixture : fixtures) {
      const auto guide = db.Match(fixture.input, lang);
      if (!guide) {
        throw std::runtime_error(fixture.id);
      }
      Require(!guide->steps.empty() && guide->title.starts_with(en ? fixture.titleEn : fixture.titleKo),
        fixture.id);
      for (const auto& step : guide->steps) {
        if (std::ranges::any_of(oldInstructions, [&step](auto phrase) { return Contains(step, phrase); })) {
          std::fprintf(stderr, "%s (%s): %s\n", fixture.id, en ? "en" : "ko", WideToUtf8(step).c_str());
          ++violations;
        }
      }
    }
  }
  Require(violations == 0, "troubleshooting steps must not tell players to disable candidate mods");
}

void TestEngineLockDeadlockTroubleshooting()
{
  using skydiag::dump_tool::TroubleshootingGuideDatabase;
  using skydiag::dump_tool::TroubleshootingMatchInput;
  TroubleshootingGuideDatabase db;
  Require(db.LoadFromJson(std::filesystem::path(__FILE__).parent_path().parent_path() / "dump_tool" / "data" /
                          "troubleshooting_guides.json"),
    "the bundled troubleshooting guides load");
  const TroubleshootingMatchInput inputs[] = {
    { .is_hang = true, .freeze_state = "engine_lock_deadlock" },
    { .exc_code = 0xE06D7363u, .is_hang = true, .freeze_state = "engine_lock_deadlock" },
    { .exc_code = 0xC0000005u, .signature_id = "D6DDDA_1597_AV", .is_hang = true, .freeze_state = "engine_lock_deadlock" },
  };
  for (const auto& input : inputs) {
    for (const auto lang : kLanguages) {
      const bool en = lang == i18n::Language::kEnglish;
      const auto guide = db.Match(input, lang);
      if (!guide) {
        throw std::runtime_error("the engine deadlock gets its own guide");
      }
      Require(guide->title == (en ? L"Game Engine Lock Deadlock" : L"게임 엔진 잠금 교착"),
        "the engine deadlock guide takes priority over exception and signature matches");
      Require(guide->steps.size() == 4u, "the engine deadlock gets its own four-step guide");
      const auto& steps = guide->steps;
      Require(Contains(steps[0], en ? L"threads and locks" : L"스레드와 잠금") &&
                Contains(steps[1], en ? L"do not remove mods" : L"모드를 빼지 마세요") &&
                Contains(steps[2], en ? L"for your game version" : L"지금 게임 버전") &&
                Contains(steps[3], en ? L"Share this report" : L"이 리포트를 공유"),
        "the guide explains the report, preserves mods, and advises finding an engine fix and sharing the report");
      for (const auto& step : steps) {
        Require(!Contains(step, L"WCT") && !Contains(step, L"disable") && !Contains(step, L"Disable") &&
                  (!en || step.size() <= 180),
          "each step avoids WCT and mod removal instructions and fits the English display limit");
      }
    }
  }
}

void TestRecommendationsDoNotDisableCandidates()
{
  using skydiag::dump_tool::internal::BuildRecommendations;
  const std::wstring_view oldInstructions[] = {
    L"Disable recently added", L"disable or update", L"Disable or update", L"repeats, disable ",
    L"Try disabling", L"or disable it", L"or disable that mod", L"disabling them one at a time",
    L"or isolate it", L"or isolate this DLL", L"update or remove that plugin",
    L"하나씩 제외", L"비활성화 후 재현", L"비활성화하고 다시 테스트", L"비활성화하여 재현",
    L"모드를 비활성화하세요", L"끄거나 업데이트", L"업데이트하거나 끄세요", L"크래시가 반복되면 끄세요",
    L"하나씩 꺼", L"빼고 시험", L"업데이트/격리", L"업데이트하거나 제거하세요",
  };
  std::size_t violations = 0;
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto check = [&](AnalysisResult r, const EvidenceBuildContext& ctx, std::wstring_view tag, const char* fixture) {
      BuildRecommendations(r, lang, ctx);
      Require(std::ranges::any_of(r.recommendations, [tag](const auto& line) { return line.starts_with(tag); }), fixture);
      for (const auto& line : r.recommendations) {
        if (std::ranges::any_of(oldInstructions, [&line](auto phrase) { return Contains(line, phrase); })) {
          std::fprintf(stderr, "%s (%s): %s\n", fixture, en ? "en" : "ko", WideToUtf8(line).c_str());
          ++violations;
        }
      }
    };

    auto dll = CrashIn(L"ExampleMod.dll", L"Example Mod");
    const auto dllContext = CrashContext(en, dll.fault_module_filename);
    check(dll, dllContext, en ? L"[Top suspect]" : L"[유력 후보]", "faulting mod");
    dll.actionable_candidates.push_back(Candidate(
      "cross_validated", i18n::ConfidenceLevel::kHigh, L"ExampleMod.dll", L"Example Mod",
      { "crash_logger_frame", "actionable_stack" }));
    const auto candidateTag = en ? L"[Actionable candidate]" : L"[행동 우선 후보]";
    check(dll, dllContext, candidateTag, "cross-validated DLL");
    auto weakContext = dllContext;
    weakContext.weakFaultLocationTopCandidate = true;
    check(dll, weakContext, candidateTag, "fault location with Crash Logger frame");
    dll.actionable_candidates[0].supporting_families = { "actionable_stack", "history_repeat" };
    check(dll, dllContext, candidateTag, "cross-validated DLL without Crash Logger");
    dll.actionable_candidates.clear();
    dll.hook_stub_race.detected = true;
    dll.hook_stub_race.target_module = dll.fault_module_filename;
    check(dll, dllContext, en ? L"[Known cause]" : L"[알려진 원인]", "hook-install race");

    auto esp = CrashIn(L"SkyrimSE.exe", L"");
    skydiag::dump_tool::AnalysisResult::CrashLoggerModReference ref{};
    ref.esp_name = L"NpcMod.esp";
    ref.best_object_type = L"Character";
    ref.form_id = L"0xFEAD081B";
    esp.crash_logger_object_refs.push_back(ref);
    auto espContext = CrashContext(en, esp.fault_module_filename);
    espContext.isGameExe = true;
    check(esp, espContext, L"[ESP/ESM]", "ESP reference and recent SKSE DLLs");

    auto hook = CrashIn(L"hdtsmp64.dll", L"Faster HDT-SMP");
    auto hookContext = CrashContext(en, hook.fault_module_filename);
    hookContext.isHookFramework = true;
    check(hook, hookContext, en ? L"[Hook framework]" : L"[훅 프레임워크]", "hook framework");
    SuspectItem stack{};
    stack.module_filename = L"ExampleMod.dll";
    stack.inferred_mod_name = L"Example Mod";
    hook.suspects.push_back(stack);
    hook.suspects_from_stackwalk = true;
    check(hook, hookContext, en ? L"[Top suspect]" : L"[유력 후보]", "non-hook stack candidate");

    auto hang = EngineCallPathHang();
    hang.main_thread_wait.blocked_state = "running_in_plugin";
    hang.main_thread_wait.blocked_top = hang.main_thread_wait.blocked_module;
    const auto threadTag = en ? L"[Main thread]" : L"[메인 스레드]";
    check(hang, FreezeContext(en), threadTag, "main thread waiting for mod code");
    hang.actionable_candidates.push_back(Candidate(
      "related", i18n::ConfidenceLevel::kMedium, L"ExampleMod.dll", L"Example Mod", { "hang_thread_group" }));
    check(hang, FreezeContext(en), en ? L"[Synchronization stall]" : L"[동기화 정지]", "synchronization stall");
    hang.freeze_analysis.state_id = "engine_spin_nan";
    hang.engine_spin.nan_detected = true;
    check(hang, FreezeContext(en), threadTag, "engine NaN loop");

    auto dialog = ModalHang(false);
    dialog.modal_dialog_wait.named_module_filename = L"SmoothCam.dll";
    dialog.modal_dialog_wait.named_module_version_issue = true;
    const auto dialogTag = en ? L"[Modal dialog]" : L"[Modal 대화상자]";
    check(dialog, FreezeContext(en), dialogTag, "incompatible plugin dialog");
    dialog.modal_dialog_wait.named_module_version_issue = false;
    dialog.modal_dialog_wait.address_library_issue.clear();
    check(dialog, FreezeContext(en), dialogTag, "generic named plugin dialog");
    dialog.modal_dialog_wait.caller_kind = "skse_runtime";
    check(dialog, FreezeContext(en), dialogTag, "SKSE plugin load dialog");
  }
  Require(violations == 0, "recommendations must not tell players to disable candidate mods");
}

void TestRecommendationsKeepDiagnosticActions()
{
  using skydiag::dump_tool::internal::BuildRecommendations;
  for (const auto lang : kLanguages) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto hasLine = [](const AnalysisResult& r, std::wstring_view tag, std::wstring_view advice) {
      return std::ranges::any_of(r.recommendations, [tag, advice](const auto& line) {
        return line.starts_with(tag) && Contains(line, advice);
      });
    };

    auto crash = CrashIn(L"NvTelemetryBridge64.dll", L"");
    crash.missing_masters.push_back(L"Gone.esm");
    crash.problematic_modules.push_back({L"SkyrimCrashGuard.dll", L"SkyrimCrashGuard", L""});
    skydiag::dump_tool::ResourceRow resource{};
    resource.is_conflict = true;
    crash.resources.push_back(resource);
    auto ctx = CrashContext(en, crash.fault_module_filename);
    ctx.isSystem = true;
    ctx.externalSoftware = L"NVIDIA";
    BuildRecommendations(crash, lang, ctx);
    Require(hasLine(crash, en ? L"[Masters]" : L"[마스터]",
      en ? L"Install missing masters or disable dependent plugins." : L"누락된 마스터를 설치하거나 의존 플러그인을 비활성화하세요."),
      "keep the missing-master fix");
    Require(hasLine(crash, en ? L"[Problem module]" : L"[문제 모듈]",
      en ? L"Disable it while you look for the cause, then reproduce the problem." : L"원인을 찾는 동안에는 비활성화하고 다시 재현해 보세요."),
      "keep the diagnostic step for modules that swallow crashes");
    Require(hasLine(crash, en ? L"[Conflict]" : L"[충돌]",
      en ? L"Adjust MO2 priority / disable mods to retest." : L"MO2에서 우선순위(모드 순서) 조정/비활성화로 재현 여부 확인"),
      "keep the file conflict check");
    Require(hasLine(crash, en ? L"[External software]" : L"[외부 프로그램]",
      en ? L"turn off its overlay and in-game features, then retest." : L"오버레이와 게임 내 기능을 끈 뒤 다시 시험해 보세요."),
      "keep the external overlay check");

    auto hang = EngineCallPathHang();
    hang.blackbox_freeze_summary.pause_gap_seconds = 60.0;
    BuildRecommendations(hang, lang, FreezeContext(en));
    Require(hasLine(hang, en ? L"[Context]" : L"[상황]",
      en ? L"close the game before the PC sleeps" : L"PC를 절전시키기 전에 게임을 끄고"),
      "keep the sleep-resume check");
    hang.recommendations.clear();
    hang.crash_logger_thread_dump_deadlock.detected = true;
    hang.main_thread_lock_owner.tid = 42;
    BuildRecommendations(hang, lang, FreezeContext(en));
    Require(hasLine(hang, en ? L"[Main thread]" : L"[메인 스레드]", L"Enable Thread Dump Hotkey = false"),
      "keep the Crash Logger setting");
  }
}

}  // namespace

int main()
{
  try {
    TestRecommendationsKeepDiagnosticActions();
    TestRecommendationsDoNotDisableCandidates();
    TestTroubleshootingStepsDoNotDisableCandidates();
    TestEngineLockDeadlockTroubleshooting();
    TestInputOrigin();
    TestPapyrusNativeCall();
    TestMissingLogOwner();
    TestCrashWithHighCandidate();
    TestCrashLoggerAutomaticFreezeExceptionAnswer();
    TestCrashLoggerFreezeDumpFaultAnswer();
    TestCrashLoggerFreezeExceptionWithSecondFault();
    TestNullCallSuspectTakesTheCandidateGrade();
    TestGameOnlyNullCallKeepsPointerScanAsContext();
    TestConsoleCommandOnTheCallStackIsNamed();
  TestCrashInAModsConsoleCommandNamesThatMod();
    TestScanSuspectBackedByAFrameIsNoNearbyClue();
    TestDeepOuterLoopFrameDoesNotBeatDirectRegisterObjectRef();
    TestPassThroughInputHookChainDoesNotOutrankDirectRegisterSpellItem();
    TestCrashWithMediumCandidateElsewhere();
    TestCrashWithLowFaultModuleOnly();
    TestCrashWithHookFramework();
    TestConflictingCandidatesNameBoth();
    TestCrashWithNoSuspect();
    TestSystemCrashFrameClueLeadsQuickAnswerAndSummary();
    TestExternalSoftware();
    TestKnownIssueUsesItsFix();
    TestHookStubRaceIsLikely();
    TestFreezeLockOwnerInGpuDriver();
    TestCrashLoggerThreadDumpDeadlock();
    TestFreezeEngineCallPathNamesNoMod();
    TestFreezeEngineSpinNan();
    TestFreezeEngineLockDeadlock();
    TestFreezeConfirmedEngineLockDeadlock();
    TestConfirmedBystanderLockRva();
    TestFreezeKnownAiPathingFix();
    TestFreezeObjectClue();
    TestModalDialog();
    TestModalDialogNamedModule();
    TestModalDialogNamesNoSingleModule();
    TestLoadingFreezeWithoutSuspect();
    TestFreezeStackScanIsWeak();
    TestStallStackScanSuspectIsNearby();
    TestFreezeStackScanSkipsPassiveHooks();
    TestDeadlockAnswerFollowsItsThreads();
    TestFreezeScanEvidenceWhenCrashAndHangSignalsOverlap();
    TestSnapshotsAndCleanExit();
    TestSummaryAndReportStartWithIt();
    TestFaultInstructionClue();
    TestFormIdFaultInstructionOutput();
    TestScriptLoaderCrashOutput();
    TestStackScanOnlyCandidateIsNearby();
    TestSystemDllStackScanSuspectIsNearby();
    TestHookFrameworkAndGameExeStackScanSuspectsAreNearby();
    TestForcedClose();
    TestFreezeAfterQuitIsASlowShutdown();
    TestDamagedSave();
    TestLoadedSavesFile();
    TestGpuDriverLog();
    TestReportReadability();
    TestCandidateFamilyLabels();
    TestTaggedInferredModNameUsesInsideModDoubt();
    TestSystemDllCrashWithConflictingCandidates();
    TestHookFrameworkCrashWithConflictingCandidates();
    TestDllCandidateSummaryUsesModuleFilenameNotEsp();
    TestActivelyRunningBlockedGameThreadIsLow();
    TestSoleRunningBlockedGameThreadStaysMedium();
    TestDeepFirstActionableProbableDecaysWeight();
    TestDeepProbableStreakDoesNotBeatDirectFault();
    TestAsymmetricConflictSelectsActualConflictingPeer();
    TestLocationRefsDoNotExhaustMaxObjectRefSlots();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
  std::printf("quick_answer_tests: all passed\n");
  return 0;
}
