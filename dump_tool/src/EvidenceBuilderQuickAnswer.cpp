// The quick answer (QuickAnswer.h): the lead the summary sentence follows,
// said in everyday words for players. It mirrors the branch order of
// BuildSummarySentence so both name the same mod, and it reads the finished
// candidates and confidence without changing them.

#include "EvidenceBuilderEvidencePipeline.h"
#include "ModNames.h"
#include "EvidenceBuilderPrivate.h"

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>
#include <string_view>
#include <utility>

#include "CandidateConsensus.h"
#include "DumpObjects.h"
#include "MainThreadWait.h"
#include "MinidumpUtil.h"
#include "Utf.h"

namespace skydiag::dump_tool::internal {
namespace {

// What the answer names.
enum class LeadType : std::uint8_t {
  kNone,
  kMod,            // a DLL or plugin of a mod
  kProgram,        // software outside the game and its mods
  kCrashLogger,    // Crash Logger's own thread dump
  kGpuDriver,      // the graphics driver side
};

// Why the lead is not certain (the why_not_certain line).
enum class Doubt : std::uint8_t {
  kNone,
  kInsideMod,        // the game crashed inside this mod
  kNullCaller,       // this mod's decoded call went to a null function pointer
  kNullFrame,        // this mod's frame was right under a null jump (call or tail jump)
  kOtherFile,        // it crashed elsewhere; clues point here
  kConflict,         // the clues are split between two mods
  kNearbyOnly,       // only seen near the crash or freeze in memory
  kPluginData,       // the game was handling this plugin's data
  kSharedMod,        // a hook framework many mods run through
  kFreezeRunning,         // this mod's code was on the stuck thread
  kMainThreadWaiter,
  kFreezeActivelyRunning, // running across WCT passes, as was another thread of its job pool
  kDeadlock,              // threads waiting on each other
  kProgram,          // the crash was inside external software
  kGpu,              // the game waited on the graphics driver
  kCrashLogger,      // the thread dump deadlock is inferred
  kKnownIssue,       // matches a known problem
  kModalCaller,      // the dialog's opener
  kModalNamed,       // the DLL the dialog names (its opener was not seen)
  kEarlierException, // ADR-0039: it failed first; the crash came while handling it
  kHandlingEarlier,  // ADR-0039: it crashed handling another file's earlier error
};

struct Lead
{
  LeadType type = LeadType::kNone;
  std::string case_id = "none";
  std::wstring name;  // mod name, program name or readable file name
  std::wstring file;  // file name only
  bool is_plugin_file = false;      // .esp/.esm/.esl
  bool is_hook_framework = false;   // update rather than disable
  bool is_actively_running = false; // Running+advancing across WCT passes with a running pool peer
  i18n::ConfidenceLevel level = i18n::ConfidenceLevel::kUnknown;
  Doubt doubt = Doubt::kNone;
  std::wstring conflict_name;  // the other mod, for Doubt::kConflict
};

bool SameFile(std::wstring_view a, std::wstring_view b)
{
  return !a.empty() && !b.empty() && minidump::WideLower(a) == minidump::WideLower(b);
}

bool IsPluginFileName(std::wstring_view name)
{
  const std::wstring lower = minidump::WideLower(name);
  const auto endsWith = [&](std::wstring_view suffix) {
    return lower.size() >= suffix.size() && lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
  };
  return endsWith(L".esp") || endsWith(L".esm") || endsWith(L".esl");
}

// Only the file name, should a path ever reach here.
std::wstring BaseName(std::wstring_view path)
{
  const auto slash = path.find_last_of(L"\\/");
  return std::wstring(slash == std::wstring_view::npos ? path : path.substr(slash + 1));
}

// The MO2 mod a module came from, from any part of the analysis that knows it.
std::wstring ModNameForModule(const AnalysisResult& r, std::wstring_view file)
{
  if (file.empty()) {
    return {};
  }
  for (const auto& c : r.actionable_candidates) {
    if (!c.mod_name.empty() && SameFile(c.module_filename, file)) {
      return c.mod_name;
    }
  }
  for (const auto& s : r.suspects) {
    if (!s.inferred_mod_name.empty() && SameFile(s.module_filename, file)) {
      return s.inferred_mod_name;
    }
  }
  if (!r.inferred_mod_name.empty() && SameFile(r.fault_module_filename, file)) {
    return r.inferred_mod_name;
  }
  if (!r.hook_stub_race.target_mod_name.empty() && SameFile(r.hook_stub_race.target_module, file)) {
    return r.hook_stub_race.target_mod_name;
  }
  if (!r.main_thread_wait.blocked_mod_name.empty() && SameFile(r.main_thread_wait.blocked_module, file)) {
    return r.main_thread_wait.blocked_mod_name;
  }
  if (!r.main_thread_lock_owner.top_mod_name.empty() && SameFile(r.main_thread_lock_owner.top_module, file)) {
    return r.main_thread_lock_owner.top_mod_name;
  }
  if (!r.modal_dialog_wait.caller_inferred_mod_name.empty() &&
      SameFile(r.modal_dialog_wait.caller_module_filename, file)) {
    return r.modal_dialog_wait.caller_inferred_mod_name;
  }
  if (!r.modal_dialog_wait.named_mod_name.empty() && SameFile(r.modal_dialog_wait.named_module_filename, file)) {
    return r.modal_dialog_wait.named_mod_name;
  }
  return {};
}

Lead ModLead(const AnalysisResult& r, std::wstring_view file, std::wstring_view modName, i18n::ConfidenceLevel level)
{
  Lead lead;
  lead.type = LeadType::kMod;
  lead.file = BaseName(file);
  // The quick answer is read by players: no modlist tags in the name.
  lead.name = ReadableModName(!modName.empty() ? std::wstring(modName) : ModNameForModule(r, lead.file));
  if (lead.name.empty()) {
    lead.name = lead.file;
  }
  lead.is_plugin_file = IsPluginFileName(lead.file);
  lead.is_hook_framework = !lead.is_plugin_file && minidump::IsKnownHookFramework(lead.file);
  lead.level = level == i18n::ConfidenceLevel::kUnknown ? i18n::ConfidenceLevel::kLow : level;
  return lead;
}

Lead CandidateLead(const AnalysisResult& r, const ActionableCandidate& candidate)
{
  const std::wstring file = !candidate.module_filename.empty() ? candidate.module_filename
    : !candidate.plugin_name.empty()                          ? candidate.plugin_name
                                                               : candidate.display_name;
  Lead lead = ModLead(r, file, candidate.mod_name, candidate.confidence_level);
  lead.case_id = CandidateHasFamily(candidate, "crash_logger_object_ref") && candidate.module_filename.empty()
    ? "object_ref"
    : "candidate";
  return lead;
}

Lead SuspectLead(const AnalysisResult& r, const SuspectItem& suspect, i18n::ConfidenceLevel level)
{
  Lead lead = ModLead(r, suspect.module_filename, suspect.inferred_mod_name, level);
  lead.case_id = lead.is_hook_framework ? "hook_framework" : "suspect";
  return lead;
}

// A system DLL or the game itself is never shown to a player as a mod to disable.
// DumpModuleIsSystemish already rejects Windows-loaded DirectX runtimes while
// letting game-folder proxies (ENB/ReShade/DXVK d3d11.dll, dxgi.dll) through;
// GPU user-mode drivers are rejected by name.
bool IsModModule(const AnalysisResult& r, std::wstring_view file)
{
  return !file.empty() && !DumpModuleIsSystemish(r, file) && !minidump::IsGameExeModule(file) &&
         !IsGraphicsDriverModule(file);
}

std::wstring CandidateName(const ActionableCandidate& candidate)
{
  if (!candidate.mod_name.empty()) {
    return candidate.mod_name;
  }
  return !candidate.display_name.empty() ? candidate.display_name : candidate.module_filename;
}

// ADR-0034: a candidate whose only execution clue is the raw stack scan (the
// stack walk named no suspect), with at most history or resource ownership
// next to it, was only seen near the crash in memory.
bool CandidateFromStackScanOnly(const AnalysisResult& r, const ActionableCandidate& candidate)
{
  if (r.suspects_from_stackwalk || !CandidateHasFamily(candidate, "actionable_stack")) {
    return false;
  }
  return std::all_of(candidate.supporting_families.begin(), candidate.supporting_families.end(),
    [](const std::string& family) {
      return family == "actionable_stack" || family == "history_repeat" || family == "resource_provider";
    });
}

// The module of a null_jump's decoded call (ADR-0019: the call is proven).
std::wstring NullCallSiteModule(const AnalysisResult& r)
{
  return r.fault_instruction.verdict == "null_jump" ? FaultCallSiteModule(r) : std::wstring{};
}

// The module of the frame right under a null_jump's fault address: the walk
// resumes at the return address on top of the stack (ADR-0019). A call put it
// there, or the module it called went to null by a tail jump, so it is the
// caller or the caller's caller. Empty when the stack does not start that way.
std::wstring NullFrameModule(const AnalysisResult& r)
{
  if (r.fault_instruction.verdict != "null_jump") {
    return {};
  }
  const auto& frames = r.ShownCallstackFrames();
  if (frames.size() < 2u || frames[0].rfind(L"0x", 0) != 0 ||
      std::wcstoull(frames[0].c_str(), nullptr, 16) != r.exc_addr) {
    return {};
  }
  const auto end = frames[1].find_first_of(L"+!");
  return end == std::wstring::npos ? std::wstring{} : frames[1].substr(0, end);
}

void SetDoubtForCrash(const AnalysisResult& r, Lead& lead)
{
  if (lead.doubt != Doubt::kNone) {
    return;
  }
  if (lead.case_id == "object_ref") {
    lead.doubt = Doubt::kPluginData;
  } else if (lead.is_hook_framework) {
    lead.doubt = Doubt::kSharedMod;
  } else if (SameFile(lead.file, NullCallSiteModule(r))) {
    lead.doubt = Doubt::kNullCaller;
  } else if (SameFile(lead.file, NullFrameModule(r))) {
    lead.doubt = Doubt::kNullFrame;
  } else if (SameFile(lead.file, r.fault_module_filename) ||
             (!r.inferred_mod_name.empty() && lead.name == ReadableModName(r.inferred_mod_name))) {
    lead.doubt = Doubt::kInsideMod;
  } else {
    lead.doubt = Doubt::kOtherFile;
  }
}

// The crash branches of BuildSummarySentence, in the same order.
Lead CrashLead(const AnalysisResult& r, const EvidenceBuildContext& ctx)
{
  const ActionableCandidate* top = r.actionable_candidates.empty() ? nullptr : &r.actionable_candidates[0];
  const ActionableCandidate* second = FindConflictPeer(r.actionable_candidates);
  const SuspectItem* topSuspect = r.suspects.empty() ? nullptr : &r.suspects[0];
  const SuspectItem* nonHookSuspect = nullptr;
  for (const auto& s : r.suspects) {
    if (IsActionableSuspect(s)) {
      nonHookSuspect = &s;
      break;
    }
  }
  const auto suspectLevel = [&r](const SuspectItem& s) { return CrashSuspectLevel(r, s); };
  // A stack-scan suspect was only seen nearby, unless its candidate rests on
  // more than the scan (a Crash Logger frame, say): that candidate's grade is
  // the one suspectLevel gives, so the doubt must not call it a weak clue.
  const auto seenOnlyNearby = [&r](const SuspectItem& s) {
    if (r.suspects_from_stackwalk || SameFile(s.module_filename, NullCallSiteModule(r))) {
      return false;
    }
    const auto* candidate = FindActionableCandidateForModule(r, s.module_filename);
    return candidate == nullptr || CandidateFromStackScanOnly(r, *candidate);
  };
  const bool topMatchesFault = top && SameFile(top->module_filename, r.fault_module_filename);
  const bool topBackedByFrame =
    top && ((r.crash_logger_direct_fault_eligible && SameFile(top->module_filename, r.crash_logger_direct_fault_module)) ||
            (r.crash_logger_first_actionable_probable_eligible &&
             SameFile(top->module_filename, r.crash_logger_first_actionable_probable_module)) ||
            (r.crash_logger_probable_streak_eligible &&
             SameFile(top->module_filename, r.crash_logger_probable_streak_module)));
  const bool topHasFrame = top && CandidateHasFamily(*top, "crash_logger_frame");
  const auto conflictLead = [&]() {
    Lead lead = CandidateLead(r, *top);
    lead.doubt = Doubt::kConflict;
    lead.conflict_name = CandidateName(*second);
    return lead;
  };

  Lead lead;
  if (ctx.hasModule && !ctx.isSystem && !ctx.isGameExe && ctx.isHookFramework) {
    const bool topIsActionableDll = top && !top->module_filename.empty() &&
      !minidump::IsKnownHookFramework(top->module_filename) && !DumpModuleIsSystemish(r, top->module_filename) &&
      !minidump::IsGameExeModule(top->module_filename);
    if (top && top->status_id == "conflicting" && second) {
      lead = conflictLead();
    } else if (topIsActionableDll && topBackedByFrame) {
      lead = CandidateLead(r, *top);
    } else if (nonHookSuspect) {
      lead = SuspectLead(r, *nonHookSuspect, suspectLevel(*nonHookSuspect));
      if (seenOnlyNearby(*nonHookSuspect)) {
        lead.doubt = Doubt::kNearbyOnly;
      }
    } else {
      const std::wstring fault = minidump::WideLower(r.fault_module_filename);
      if (fault == L"crashlogger.dll" || fault == L"crashloggersse.dll") {
        return lead;  // Crash Logger's own secondary fault names no mod.
      }
      lead = ModLead(r, r.fault_module_filename, r.inferred_mod_name, i18n::ConfidenceLevel::kLow);
      lead.case_id = "hook_framework";
    }
  } else if (ctx.hasModule && !ctx.isSystem && !ctx.isGameExe) {
    const bool weakFaultLocation = ctx.weakFaultLocationTopCandidate;
    if (topMatchesFault && weakFaultLocation) {
      lead = CandidateLead(r, *top);
    } else if (top && top->status_id == "conflicting" && second) {
      lead = conflictLead();
    } else if (topMatchesFault &&
               (top->status_id == "cross_validated" || top->status_id == "related" ||
                top->status_id == "reference_clue")) {
      lead = CandidateLead(r, *top);
    } else if (top && (top->status_id == "cross_validated" || top->status_id == "related")) {
      lead = CandidateLead(r, *top);
    } else {
      lead = ModLead(r, r.fault_module_filename, r.inferred_mod_name, i18n::ConfidenceLevel::kLow);
      lead.case_id = "fault_module";
    }
  } else if (ctx.hasModule && ctx.isSystem) {
    if (top && top->status_id == "conflicting" && second) {
      lead = conflictLead();
    } else if (top && top->status_id == "cross_validated") {
      lead = CandidateLead(r, *top);
    } else if (top && topHasFrame && topBackedByFrame) {
      lead = CandidateLead(r, *top);
    } else if (top && top->status_id == "related" && top->standalone_callstack) {
      lead = CandidateLead(r, *top);
    } else if (nonHookSuspect) {
      lead = SuspectLead(r, *nonHookSuspect, suspectLevel(*nonHookSuspect));
      if (seenOnlyNearby(*nonHookSuspect)) {
        lead.doubt = Doubt::kNearbyOnly;
      }
    } else if (topSuspect) {
      // The summary names it at Low; a system DLL is not a mod to disable.
      if (IsModModule(r, topSuspect->module_filename)) {
        lead = SuspectLead(r, *topSuspect, i18n::ConfidenceLevel::kLow);
        if (!r.suspects_from_stackwalk) {
          lead.doubt = Doubt::kNearbyOnly;
        }
      }
    } else if (r.exc_code == 0xE06D7363u) {
      return lead;
    } else if (!ctx.externalSoftware.empty()) {
      lead.type = LeadType::kProgram;
      lead.case_id = "external_software";
      lead.name = ctx.externalSoftware;
      lead.file = BaseName(r.fault_module_filename);
      lead.level = i18n::ConfidenceLevel::kLow;
      lead.doubt = Doubt::kProgram;
      return lead;
    }
  } else if (ctx.hasModule && ctx.isGameExe) {
    const auto* culpritRef = FirstCulpritObjectRef(r);
    if (top && top->status_id == "conflicting" && second) {
      lead = conflictLead();
    } else if (top &&
               (top->status_id == "cross_validated" || (topHasFrame && topBackedByFrame) || top->status_id == "related" ||
                (top->status_id == "reference_clue" &&
                 (topHasFrame || CandidateHasFamily(*top, "crash_logger_object_ref") ||
                  CandidateHasFamily(*top, "actionable_stack"))))) {
      lead = CandidateLead(r, *top);
    } else if (nonHookSuspect && r.suspects_from_stackwalk) {
      lead = SuspectLead(r, *nonHookSuspect, suspectLevel(*nonHookSuspect));
    } else if (culpritRef) {
      lead = ModLead(r, culpritRef->esp_name, L"", i18n::ConfidenceLevel::kMedium);
      lead.case_id = "object_ref";
    } else if (topSuspect && minidump::IsKnownHookFramework(topSuspect->module_filename)) {
      lead = SuspectLead(r, *topSuspect, i18n::ConfidenceLevel::kLow);
      if (!r.suspects_from_stackwalk) {
        lead.doubt = Doubt::kNearbyOnly;
      }
    } else if (topSuspect && IsModModule(r, topSuspect->module_filename)) {
      lead = SuspectLead(
        r, *topSuspect, r.suspects_from_stackwalk ? suspectLevel(*topSuspect) : i18n::ConfidenceLevel::kLow);
      if (!r.suspects_from_stackwalk) {
        lead.doubt = Doubt::kNearbyOnly;
      }
    }
  } else if (FaultJumpedIntoFreedCode(r)) {
    // The caller of freed code is no suspect on that alone, and who freed it
    // is not in the dump (FaultJumpedIntoFreedCode). The helper's record may
    // name whose hook the freed code was (ADR-0024): Medium for a recorded
    // stub at the address, Low for the page's stubs; otherwise no lead.
    // how_it_crashed still says what happened.
    const auto& freed = r.freed_hook;
    if (freed.detected && !freed.owner_module.empty()) {
      lead = ModLead(r, freed.owner_module, freed.owner_mod_name,
        freed.exact ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow);
      lead.case_id = "freed_hook_owner";
    }
  } else if (topSuspect && IsModModule(r, topSuspect->module_filename)) {
    lead = SuspectLead(r, *topSuspect, suspectLevel(*topSuspect));
    if (seenOnlyNearby(*topSuspect)) {
      lead.doubt = Doubt::kNearbyOnly;
    }
  }
  if (lead.type == LeadType::kMod && lead.is_plugin_file && lead.case_id == "candidate") {
    lead.case_id = "object_ref";
  }
  // The module the crash is in is more than a nearby slot (kInsideMod).
  if (lead.doubt == Doubt::kNone && lead.case_id == "candidate" && top && CandidateFromStackScanOnly(r, *top) &&
      SameFile(lead.file, BaseName(top->module_filename)) && !SameFile(lead.file, BaseName(r.fault_module_filename))) {
    lead.doubt = Doubt::kNearbyOnly;
  }
  // ADR-0039: the crash came while the thread handled an earlier exception.
  // A doubt already set (split clues, only seen nearby) says more, and so do
  // the leads with a reason of their own (a hook framework many mods run
  // through, the owner of a freed hook, a plugin's data).
  const bool plainModLead = lead.type == LeadType::kMod && !lead.is_hook_framework &&
    (lead.case_id == "suspect" || lead.case_id == "candidate" || lead.case_id == "fault_module");
  if (plainModLead && lead.doubt == Doubt::kNone && r.earlier_exception.detected) {
    const auto& earlier = r.earlier_exception;
    if (earlier.module_is_mod && SameFile(lead.file, BaseName(earlier.module_filename))) {
      lead.case_id = "earlier_exception";
      lead.doubt = Doubt::kEarlierException;
    } else if (SameFile(lead.file, BaseName(earlier.handler_module_filename)) &&
               !SameFile(earlier.handler_module_filename, earlier.module_filename)) {
      lead.doubt = Doubt::kHandlingEarlier;
    }
  }
  if (lead.type != LeadType::kNone) {
    SetDoubtForCrash(r, lead);
  }
  return lead;
}

Lead GpuLead(std::wstring_view driver, i18n::ConfidenceLevel level, bool en)
{
  Lead lead;
  lead.type = LeadType::kGpuDriver;
  lead.case_id = "gpu_driver";
  lead.name = en ? L"the graphics driver" : L"그래픽 드라이버";
  lead.file = BaseName(driver);
  lead.level = level;
  lead.doubt = Doubt::kGpu;
  return lead;
}

// The freeze branches of BuildSummarySentence, in the same order.
Lead FreezeLead(const AnalysisResult& r, const EvidenceBuildContext& ctx)
{
  const bool en = ctx.en;
  const SuspectItem* suspect = FindFreezeDisplaySuspect(r, ctx);
  const SuspectItem* nonHookSuspect = nullptr;
  for (const auto& s : r.suspects) {
    if (IsActionableSuspect(s)) {
      nonHookSuspect = &s;
      break;
    }
  }
  const auto suspectLevel = [](const SuspectItem& s) {
    return s.confidence_level == i18n::ConfidenceLevel::kUnknown ? i18n::ConfidenceLevel::kMedium : s.confidence_level;
  };
  const auto& wait = r.main_thread_wait;
  const auto& owner = r.main_thread_lock_owner;

  Lead lead;
  if (r.modal_dialog_wait.detected) {
    const auto& modal = r.modal_dialog_wait;
    lead.case_id = "modal_dialog";
    if ((modal.caller_kind == "plugin" || modal.caller_kind == "hook_framework") &&
        !modal.caller_module_filename.empty()) {
      const auto level = (modal.window_evidence && modal.stack_evidence) ? i18n::ConfidenceLevel::kHigh
                                                                          : i18n::ConfidenceLevel::kMedium;
      lead = ModLead(r, modal.caller_module_filename, modal.caller_inferred_mod_name, level);
      lead.case_id = "modal_dialog";
      lead.doubt = Doubt::kModalCaller;
    } else if (!modal.named_module_filename.empty()) {
      // No opener on the stack: the dialog's own title or text names the DLL.
      lead = ModLead(r, modal.named_module_filename, modal.named_mod_name, modal.named_module_level);
      lead.case_id = "modal_dialog";
      lead.doubt = Doubt::kModalNamed;
    }
    return lead;
  }
  if (r.crash_logger_thread_dump_deadlock.detected && owner.tid != 0u) {
    lead.type = LeadType::kCrashLogger;
    lead.case_id = "crash_logger_thread_dump";
    lead.name = en ? L"Crash Logger's thread dump" : L"Crash Logger의 스레드 덤프 기능";
    lead.file = BaseName(r.crash_logger_thread_dump_deadlock.crash_logger_module);
    lead.level = CrashLoggerThreadDumpDeadlockConfidence(owner, r.crash_logger_thread_dump_deadlock);
    lead.doubt = Doubt::kCrashLogger;
    return lead;
  }
  if (r.freeze_analysis.state_id == "engine_lock_deadlock") {
    // No mod is named: game threads deadlocked on the engine's own locks
    // (BuildQuickAnswer says so in its own words).
    lead.case_id = "engine_lock_deadlock";
    return lead;
  }
  if (r.engine_spin.nan_detected) {
    // No mod is named: the engine looped on a NaN value (BuildQuickAnswer
    // says so in its own words).
    lead.case_id = "engine_spin_nan";
    return lead;
  }
  if (r.hang_thread_module_consensus.has_consensus) {
    const auto& file = r.hang_thread_module_consensus.module_filename;
    if (IsModModule(r, file)) {
      lead = ModLead(r, file, L"", i18n::ConfidenceLevel::kMedium);
      lead.case_id = "thread_group";
      lead.doubt = Doubt::kFreezeRunning;
    }
    return lead;
  }
  if (r.freeze_analysis.state_id == "deadlock_likely" || r.freeze_analysis.state_id == "loader_stall_likely") {
    const bool nameSuspect = suspect && !(IsBystanderWait(wait) && r.suspects_from_main_thread);
    if (nameSuspect && IsModModule(r, suspect->module_filename)) {
      if (!r.suspects_from_stackwalk) {
        // The stack walk named no module, so the suspect is from the pointer
        // scan: only seen nearby, at Low, as in the last branch below.
        lead = SuspectLead(r, *suspect, i18n::ConfidenceLevel::kLow);
        lead.doubt = Doubt::kNearbyOnly;
      } else {
        lead = SuspectLead(r, *suspect, suspectLevel(*suspect));
        lead.doubt = r.freeze_analysis.state_id == "deadlock_likely" ? Doubt::kDeadlock : Doubt::kFreezeRunning;
      }
    }
    return lead;
  }
  if (owner.tid != 0u) {
    const auto level = owner.confirmed ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
    if (IsLockOwnerInGraphicsStack(owner)) {
      return GpuLead(owner.top_module, level, en);
    }
    if (IsModModule(r, owner.top_module) && !minidump::IsKnownHookFramework(owner.top_module)) {
      lead = ModLead(r, owner.top_module, owner.top_mod_name, level);
      lead.case_id = "lock_owner";
      lead.doubt = Doubt::kFreezeRunning;
    }
    return lead;
  }
  if (IsBystanderWait(wait) && (r.suspects_from_main_thread || r.suspects.empty() || HasBlockedGameThread(wait))) {
    if (wait.kind == "graphics_driver_wait") {
      return GpuLead(wait.waiting_module, i18n::ConfidenceLevel::kLow, en);
    }
    if (HasBlockedGameThread(wait)) {
      const bool activeRunning = IsBlockedGameThreadActivelyRunning(wait);
      const auto level = activeRunning
        ? i18n::ConfidenceLevel::kLow
        : i18n::ConfidenceLevel::kMedium;
      lead = ModLead(r, wait.blocked_module, wait.blocked_mod_name, level);
      lead.case_id = "blocked_thread";
      lead.is_actively_running = activeRunning;
      lead.doubt = activeRunning ? Doubt::kFreezeActivelyRunning : Doubt::kFreezeRunning;
      return lead;
    }
    if (wait.engine_wait_detail == "gpu_query_poll") {
      return GpuLead(L"", i18n::ConfidenceLevel::kLow, en);
    }
    return lead;
  }
  if (ctx.mainThreadWaiter) {
    lead = SuspectLead(r, *ctx.mainThreadWaiter, ctx.mainThreadWaiter->confidence_level);
    lead.case_id = "main_thread_waiter";
    lead.doubt = Doubt::kMainThreadWaiter;
    return lead;
  }
  if (suspect) {
    const bool topIsHookOrSystem = minidump::IsKnownHookFramework(suspect->module_filename) ||
      minidump::IsSystemishModuleAt(suspect->module_filename, suspect->module_path);
    if (!r.suspects_from_stackwalk) {
      if (IsModModule(r, suspect->module_filename)) {
        lead = SuspectLead(r, *suspect, i18n::ConfidenceLevel::kLow);
        lead.doubt = Doubt::kNearbyOnly;
      }
    } else if (topIsHookOrSystem && nonHookSuspect) {
      lead = SuspectLead(r, *nonHookSuspect, suspectLevel(*nonHookSuspect));
      lead.doubt = Doubt::kFreezeRunning;
    } else if (IsModModule(r, suspect->module_filename)) {
      lead = SuspectLead(r, *suspect, suspectLevel(*suspect));
      lead.doubt = Doubt::kFreezeRunning;
    }
  }
  return lead;
}

std::string LikelihoodId(i18n::ConfidenceLevel level)
{
  switch (level) {
    case i18n::ConfidenceLevel::kHigh: return "high";
    case i18n::ConfidenceLevel::kMedium: return "medium";
    default: return "low";
  }
}

std::wstring LikelihoodText(i18n::ConfidenceLevel level, bool en)
{
  switch (level) {
    case i18n::ConfidenceLevel::kHigh: return en ? L"likely" : L"가능성 높음";
    case i18n::ConfidenceLevel::kMedium: return en ? L"possible" : L"가능성 중간";
    default: return en ? L"weak" : L"가능성 낮음";
  }
}

std::wstring Display(const Lead& lead)
{
  if (lead.file.empty() || lead.file == lead.name) {
    return lead.name;
  }
  return lead.name + L" (" + lead.file + L")";
}

std::wstring KindPhrase(std::string_view kind, bool en)
{
  if (kind == "crash") {
    return en ? L"The game crashed to desktop (CTD)." : L"게임이 튕겼습니다(CTD).";
  }
  if (kind == "loading") {
    return en ? L"The game froze on a loading screen." : L"로딩 화면에서 게임이 멈췄습니다(무한 로딩).";
  }
  if (kind == "freeze") {
    return en ? L"The game froze." : L"게임이 멈췄습니다(프리징).";
  }
  return en ? L"The game stopped working." : L"게임에 문제가 생겼습니다.";
}

std::wstring SuspectPhrase(const Lead& lead, bool en)
{
  switch (lead.type) {
    case LeadType::kMod:
      return (en ? L"Suspected mod: " : L"의심되는 모드: ") + Display(lead);
    case LeadType::kProgram:
      return (en ? L"Suspected program: " : L"의심되는 프로그램: ") + Display(lead);
    case LeadType::kCrashLogger:
    case LeadType::kGpuDriver:
      return (en ? L"Suspected cause: " : L"의심되는 원인: ") + Display(lead);
    default:
      return en ? L"The tool could not name a mod." : L"원인 모드는 특정하지 못했습니다.";
  }
}

std::wstring ActionFor(const Lead& lead, bool en)
{
  switch (lead.type) {
    case LeadType::kMod:
      if (lead.is_actively_running) {
        return en ? (L"Confirm whether " + lead.name + L" appears in the same freeze again before disabling it.")
                  : (lead.name + L" 모드를 바로 끄지 말고, 같은 프리징이 반복될 때도 이 모드가 다시 나오는지 먼저 확인하세요.");
      }
      if (lead.is_hook_framework) {
        return en ? (L"Update " + lead.name +
                      L" to its latest version, then play again (many mods rely on it, so disable it only to test).")
                  : (lead.name +
                      L"을(를) 최신 버전으로 업데이트한 뒤 다시 플레이해 보세요(다른 모드들이 기대는 모드라 끄는 것은 시험할 때만).");
      }
      if (lead.is_plugin_file) {
        return en ? (L"Disable or update " + lead.name + L" (or the mod that contains it), then play again.")
                  : (lead.name + L" 플러그인(또는 그 플러그인이 든 모드)을 끄거나 업데이트한 뒤 다시 플레이해 보세요.");
      }
      return en ? (L"Disable or update " + lead.name + L", then play again.")
                : (lead.name + L" 모드를 끄거나 업데이트한 뒤 다시 플레이해 보세요.");
    case LeadType::kProgram:
      return en ? (L"Update or reinstall " + lead.name + L", or turn its overlay off, then play again.")
                : (lead.name + L"을(를) 업데이트하거나 다시 설치하고, 오버레이가 있다면 끈 뒤 다시 플레이해 보세요.");
    case LeadType::kCrashLogger:
      return en ? L"Don't press Crash Logger's thread dump hotkey (or turn that hotkey off in Crash Logger's settings)."
                : L"Crash Logger의 스레드 덤프 단축키를 누르지 마세요(또는 Crash Logger 설정에서 그 단축키를 끄세요).";
    case LeadType::kGpuDriver:
      return en ? L"Update or clean-install the graphics driver, then play again with frame generation and upscalers "
                  L"turned off."
                : L"그래픽 드라이버를 업데이트하거나 클린 설치한 뒤, 프레임 생성과 업스케일러를 끄고 다시 플레이해 보세요.";
    default:
      return en ? L"Share this report when asking for help." : L"도움을 요청할 때 이 리포트를 함께 공유하세요.";
  }
}

std::wstring WhyFor(const Lead& lead, std::string_view kind, bool en)
{
  const bool freeze = kind == "freeze" || kind == "loading";
  switch (lead.doubt) {
    case Doubt::kInsideMod:
      return en ? L"The game crashed inside this mod, but another mod can cause a crash that shows up here."
                : L"게임이 이 모드 안에서 튕겼지만, 다른 모드가 일으킨 문제가 여기서 드러나는 경우도 있습니다.";
    case Doubt::kNullCaller:
      return en ? L"This mod's code called an empty (null) function pointer. Whether that pointer was this mod's own "
                  L"or one another mod left empty cannot be told from the dump."
                : L"이 모드의 코드가 비어 있는(null) 함수 포인터를 불러 튕겼습니다. 그 포인터가 이 모드의 것인지, "
                  L"다른 모드가 비워 둔 것인지는 덤프만으로 알 수 없습니다.";
    case Doubt::kNullFrame:
      return en ? L"This mod's code was at the top of the call stack when the game went to an empty (null) function "
                  L"pointer, but whether this mod called it or code this mod called jumped there cannot be told from "
                  L"the dump."
                : L"빈(null) 함수 포인터로 넘어갈 때 콜스택 맨 위에 이 모드의 코드가 있었지만, 이 모드가 직접 불렀는지 "
                  L"이 모드가 부른 다른 코드에서 넘어갔는지는 덤프만으로 알 수 없습니다.";
    case Doubt::kOtherFile:
      return en ? L"The crash happened in another file and the clues point to this mod, but they are not strong enough "
                  L"to be sure."
                : L"튕긴 곳은 다른 파일이고 단서가 이 모드를 가리키지만, 확신할 만큼 강하지는 않습니다.";
    case Doubt::kConflict:
      return en ? (L"The clues are split between this mod and " + lead.conflict_name + L"; check both.")
                : (L"단서가 이 모드와 " + lead.conflict_name + L"(으)로 갈립니다. 둘 다 확인해 보세요.");
    case Doubt::kNearbyOnly:
      return freeze
        ? (en ? L"This mod was only seen nearby in memory when the game froze, which is a weak clue."
              : L"이 모드는 게임이 멈출 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다.")
        : (en ? L"This mod was only seen nearby in memory when the game crashed, which is a weak clue."
              : L"이 모드는 게임이 튕길 때 메모리 근처에서 보였을 뿐이라 약한 단서입니다.");
    case Doubt::kPluginData:
      return en ? L"The game was handling something from this plugin when it crashed, but another mod working with it "
                  L"can be the real cause."
                : L"게임이 튕길 때 이 플러그인의 데이터를 처리하고 있었지만, 그 데이터를 다루던 다른 모드가 진짜 원인일 수도 있습니다.";
    case Doubt::kSharedMod:
      return en ? L"Many mods run through this one, so the problem may come from another mod."
                : L"여러 모드가 이 모드를 거쳐 동작하므로, 문제가 다른 모드에서 왔을 수도 있습니다.";
    case Doubt::kFreezeRunning:
      return en ? L"This mod was busy when the game froze, but it may only have been waiting for something else."
                : L"게임이 멈출 때 이 모드가 동작 중이었지만, 다른 무언가를 기다리고 있었을 수도 있습니다.";
    case Doubt::kMainThreadWaiter:
      return en ? L"The game's main thread was waiting in a call made from this mod. The dump alone cannot tell "
                  L"whether it was waiting for heavy work the mod started or for another thread."
                : L"게임 메인 스레드가 이 모드의 코드에서 시작된 대기에 머물러 있었습니다. 이 모드가 시작한 무거운 작업을 "
                  L"기다렸는지, 다른 스레드를 기다렸는지는 덤프만으로 알 수 없습니다.";
    case Doubt::kFreezeActivelyRunning:
      return en ? L"This mod's thread and another worker of the same kind were still running when the game froze, "
                  L"so this may have been normal work in progress."
                : L"게임이 멈췄을 때 이 모드의 스레드와 같은 종류의 다른 작업 스레드도 계속 실행 중이었기 때문에, "
                  L"평소처럼 진행 중이던 작업일 수 있습니다.";
    case Doubt::kDeadlock:
      return en ? L"Parts of the game were waiting on each other and this mod was one of them, but it may only have "
                  L"been waiting too."
                : L"게임의 여러 작업이 서로를 기다리다 멈췄고 이 모드도 그중 하나였지만, 이 모드 역시 기다리던 쪽일 수 있습니다.";
    case Doubt::kProgram:
      return en ? L"The game crashed inside this program, but a mod can cause a crash that shows up here."
                : L"게임이 이 프로그램 안에서 튕겼지만, 모드가 일으킨 문제가 여기서 드러나는 경우도 있습니다.";
    case Doubt::kGpu:
      return en ? L"The game was waiting on the graphics driver when it froze, but graphics mods or running out of "
                  L"video memory can look the same."
                : L"멈출 때 게임이 그래픽 드라이버를 기다리고 있었지만, 그래픽 모드나 비디오 메모리 부족도 같은 모습으로 나타납니다.";
    case Doubt::kCrashLogger:
      return en ? L"Crash Logger was taking a thread dump when the game stopped, but that it got stuck is inferred, not "
                  L"seen directly."
                : L"게임이 멈출 때 Crash Logger가 스레드 덤프를 만들고 있었지만, 그 기능이 멈춘 것은 직접 본 것이 아니라 추정입니다.";
    case Doubt::kKnownIssue:
      return en ? L"This crash looks like a known problem, but another cause can look the same."
                : L"이 튕김은 알려진 문제와 모양이 같지만, 다른 원인이 같은 모양을 만들 수도 있습니다.";
    case Doubt::kModalCaller:
      return en ? L"This mod opened the window, but the window may be about another mod."
                : L"이 모드가 창을 띄웠지만, 창의 내용은 다른 모드에 대한 것일 수도 있습니다.";
    case Doubt::kModalNamed:
      return en ? L"The error window names this mod's file, but which mod opened the window was not seen."
                : L"오류 창에 이 모드의 파일 이름이 적혀 있지만, 창을 띄운 모드를 직접 확인하지는 못했습니다.";
    case Doubt::kEarlierException:
      return en ? L"This mod hit an error first, and the game crashed while that error was being handled. Whether the "
                  L"error would have been handled without that crash, or the code handling it made things worse, cannot "
                  L"be told from the dump."
                : L"이 모드에서 먼저 오류가 났고, 게임은 그 오류를 처리하는 중에 튕겼습니다. 그 오류가 원래 처리될 수 "
                  L"있었는지, 처리하던 쪽이 문제를 키웠는지는 덤프만으로 알 수 없습니다.";
    case Doubt::kHandlingEarlier:
      return en ? L"The game crashed inside this mod while it was handling an error that happened first in another "
                  L"file, and that earlier error may be the real problem."
                : L"게임은 이 모드가 다른 파일에서 먼저 난 오류를 처리하던 중에 튕겼습니다. 먼저 난 그 오류가 진짜 문제일 "
                  L"수도 있습니다.";
    default:
      return {};
  }
}

// "[Known cause] Move ... again. It can come back ..." -> "Move ... again."
std::wstring FirstSentenceWithoutTag(std::wstring text)
{
  if (!text.empty() && text.front() == L'[') {
    const auto end = text.find(L']');
    if (end != std::wstring::npos) {
      text.erase(0, end + 1);
    }
  }
  while (!text.empty() && std::iswspace(text.front())) {
    text.erase(0, 1);
  }
  const auto stop = text.find(L". ");
  if (stop != std::wstring::npos) {
    text.erase(stop + 1);
  }
  return text;
}

QuickAnswer Finish(std::string kind, const Lead& lead, bool en)
{
  QuickAnswer answer;
  answer.kind = std::move(kind);
  answer.case_id = lead.case_id;
  if (lead.type != LeadType::kNone) {
    answer.likelihood = LikelihoodId(lead.level);
    answer.likelihood_text = LikelihoodText(lead.level, en);
    answer.suspect_mod = lead.name;
    answer.suspect_file = lead.file;
    if (lead.level != i18n::ConfidenceLevel::kHigh) {
      answer.why_not_certain = WhyFor(lead, answer.kind, en);
    }
  }
  answer.headline = KindPhrase(answer.kind, en) + L" " + SuspectPhrase(lead, en);
  answer.action = ActionFor(lead, en);
  return answer;
}

// ADR-0010 addendum: the form the stuck thread held, after the doubt it
// belongs to. Never a lead: it names no mod as the cause.
void AddFreezeObjectClue(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  if (answer.why_not_certain.empty()) {
    return;
  }
  if (const auto clue = FreezeTargetObjectClue(r, en); !clue.empty()) {
    answer.why_not_certain += L" " + clue + L".";
  }
}

// ADR-0019: what the faulting instruction did, on a line of its own so it is
// there with or without a doubt line. Never a lead: it says how the game
// crashed, not which mod made it.
// ADR-0039: an earlier exception the crash came while handling goes first.
void AddFaultInstructionClue(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  answer.how_it_crashed = DescribeFaultInstructionPlain(r.fault_instruction, en);
  if (r.earlier_exception.detected) {
    const auto earlier = earlier_exception::DescribePlain(r.earlier_exception, r.exc_code, en);
    answer.how_it_crashed = answer.how_it_crashed.empty() ? earlier : earlier + L" " + answer.how_it_crashed;
  }
}

QuickAnswer LaterCrashAnswer(const AnalysisResult& r, bool en)
{
  QuickAnswer answer;
  answer.kind = "crash";
  answer.case_id = "crash_logger_later_crash";
  answer.likelihood = LikelihoodId(i18n::ConfidenceLevel::kLow);
  answer.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kLow, en);

  const std::wstring_view location = r.crash_logger_exception_location;
  const auto modulePath = location.substr(0, location.rfind(L'+'));
  const auto module = BaseName(modulePath);
  if (r.crash_logger_exception_module_is_mod) {
    const auto lead = ModLead(r, module, {}, i18n::ConfidenceLevel::kLow);
    answer.suspect_mod = lead.name;
    answer.suspect_file = lead.file;
  }

  const auto& faultFile = r.fault_module_filename;
  const std::wstring earlierModule = IsModModule(r, faultFile)
    ? ModLead(r, faultFile, {}, i18n::ConfidenceLevel::kLow).name : faultFile;
  const std::wstring earlierLabel = earlierModule.empty() ? L""
    : (en ? L" (" : L"(") + earlierModule + L")";
  const auto interval = CrashLoggerLaterCrashInterval(r, en);
  answer.headline = KindPhrase(answer.kind, en);
  if (en) {
    const std::wstring when = interval.empty() ? L"within a few seconds before" : interval + L" before";
    answer.headline += L" This dump captured an earlier exception" + earlierLabel +
      L" the game was handling on another thread " + when +
      L" the crash that ended the game. Crash Logger recorded that crash at " + r.crash_logger_exception_location + L".";
  } else {
    answer.headline += interval.empty()
      ? L" 이 덤프는 게임이 다른 스레드에서 처리하던 앞선 예외" + earlierLabel +
        L"를 찍었습니다. 몇 초 안에 게임을 끝낸 크래시가 났습니다."
      : L" 이 덤프는 게임을 끝낸 크래시가 아니라, 그보다 " + interval +
        L" 앞서 다른 스레드에서 나서 게임이 처리하던 예외" + earlierLabel + L"를 찍었습니다.";
    answer.headline += L" 게임을 끝낸 크래시는 Crash Logger 로그에 있습니다: " + r.crash_logger_exception_location + L".";
  }
  if (!answer.suspect_mod.empty()) {
    answer.headline += en
      ? L" That location is in " + answer.suspect_mod + L" (" + answer.suspect_file + L")."
      : L" 그 위치는 " + answer.suspect_mod + L"(" + answer.suspect_file + L")입니다.";
  }

  const auto logFile = BaseName(r.crash_logger_log_path);
  answer.action = en
    ? L"Check the relevant objects and the call stack for that crash in the Crash Logger log (" + logFile +
      L"), and share that log when asking for help."
    : L"Crash Logger 로그(" + logFile +
      L")에서 그 크래시의 관련 오브젝트와 콜스택을 확인하고, 도움을 요청할 때 그 로그를 함께 공유하세요.";
  if (!earlierModule.empty() && !SameFile(module, faultFile)) {
    answer.action += en ? L" Do not treat " + earlierModule + L" from this dump as the cause of the crash."
                        : L" 덤프에 찍힌 " + earlierModule + L"은(는) 이 크래시의 원인으로 보지 마세요.";
  }
  answer.why_not_certain = en
    ? L"This dump does not hold the crash that ended the game, so that crash is seen only through the Crash Logger log."
    : L"이 덤프에는 게임을 끝낸 크래시가 담겨 있지 않아, 그 크래시는 Crash Logger 로그로만 봤습니다.";
  return answer;
}

// ADR-0036 addendum: the exception that reached the top-level filter while
// this one was being checked (B) has its own dump and ended the game. As for
// the later crash a Crash Logger log shows (LaterCrashAnswer), but from the
// helper's own record, on either thread, and it points to B's dump.
QuickAnswer SecondFaultAnswer(const AnalysisResult& r, bool en)
{
  const auto& second = *r.incident_second_fault;
  QuickAnswer answer;
  answer.kind = "crash";
  answer.case_id = "second_fault_crash";
  answer.likelihood = LikelihoodId(i18n::ConfidenceLevel::kLow);
  answer.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kLow, en);
  if (second.module_is_mod) {
    const auto lead = ModLead(r, second.module_filename, second.inferred_mod_name, i18n::ConfidenceLevel::kLow);
    answer.suspect_mod = lead.name;
    answer.suspect_file = lead.file;
  }

  const auto& faultFile = r.fault_module_filename;
  const std::wstring earlierModule = IsModModule(r, faultFile)
    ? ModLead(r, faultFile, {}, i18n::ConfidenceLevel::kLow).name : faultFile;
  const std::wstring earlierLabel = earlierModule.empty() ? L""
    : (en ? L" (" : L"(") + earlierModule + L")";
  const auto thread = SecondFaultThread(r, en);
  const auto interval = SecondFaultInterval(r, en);
  const auto file = Utf8ToWide(second.dump_filename);
  const auto location = SecondFaultLocation(r);
  const bool anotherCrash = CrashLoggerShowsAnotherCrash(r);
  const auto logFile = BaseName(r.crash_logger_log_path);
  answer.headline = KindPhrase(answer.kind, en);
  // With another crash in the Crash Logger log, B only may have ended the game.
  if (en) {
    answer.headline += L" This dump captured an earlier exception" + earlierLabel + L" the game was handling " +
      (thread.empty() ? L"" : thread + L" ") + (interval.empty() ? L"before" : interval + L" before") +
      (anotherCrash ? L" a crash that may have ended the game. That crash (" : L" the crash that ended the game. That crash (") +
      location + L") has its own dump: " + file + L".";
  } else {
    answer.headline += L" 이 덤프는 게임을 끝낸 크래시가 아니라, 그보다 " + (interval.empty() ? L"" : interval + L" ") +
      L"앞서 " + (thread.empty() ? L"" : thread + L" ") + L"나서 게임이 처리하던 예외" + earlierLabel +
      L"를 찍었습니다. 게임을 " + (anotherCrash ? L"끝냈을 수 있는" : L"끝낸") + L" 크래시(" + location + L")의 덤프는 " +
      file + L"에 따로 남았습니다.";
  }
  if (!answer.suspect_mod.empty()) {
    answer.headline += en
      ? L" That location is in " + answer.suspect_mod + L" (" + answer.suspect_file + L")."
      : L" 그 위치는 " + answer.suspect_mod + L"(" + answer.suspect_file + L")입니다.";
  }

  answer.action = en ? L"Open " + file + L" in the viewer to see the analysis of that crash."
                     : L"뷰어에서 " + file + L" 파일을 열어 그 크래시의 분석을 확인하세요.";
  if (second.crash_logger_log_is_second) {
    answer.action += en ? L" The Crash Logger log (" + logFile + L") recorded the same crash."
                        : L" Crash Logger 로그(" + logFile + L")도 같은 크래시를 기록했습니다.";
  } else if (anotherCrash) {
    answer.action += en
      ? L" The Crash Logger log (" + logFile + L") recorded another crash (" + AnotherCrashLabel(r, en) +
          L"); check that log too."
      : L" Crash Logger 로그(" + logFile + L")에는 다른 크래시(" + AnotherCrashLabel(r, en) +
          L")가 기록됐으니 그 로그도 확인하세요.";
  }
  // The other crash may be in this dump's module: then it is not set aside.
  const std::wstring_view otherLocation = r.crash_logger_exception_location;
  const auto otherModule = BaseName(otherLocation.substr(0, otherLocation.rfind(L'+')));
  if (!earlierModule.empty() && !SameFile(second.module_filename, faultFile) &&
      !(anotherCrash && SameFile(otherModule, faultFile))) {
    answer.action += en ? L" Do not treat " + earlierModule + L" from this dump as the cause of the crash."
                        : L" 덤프에 찍힌 " + earlierModule + L"은(는) 이 크래시의 원인으로 보지 마세요.";
  }
  answer.why_not_certain = anotherCrash
    ? (en ? L"This dump does not hold the crash that ended the game, and the Crash Logger log names another crash, so "
            L"which of the two ended the game is not certain."
          : L"이 덤프에는 게임을 끝낸 크래시가 담겨 있지 않고, Crash Logger 로그는 다른 크래시를 기록해 둘 중 어느 것이 "
            L"게임을 끝냈는지 확실하지 않습니다.")
    : (en ? L"This dump does not hold the crash that ended the game, so that crash is examined in its own dump."
          : L"이 덤프에는 게임을 끝낸 크래시가 담겨 있지 않아, 그 크래시는 따로 남은 덤프에서 확인해야 합니다.");
  return answer;
}

// ADR-0034: with no mod named, a crash mechanism that has its own headline
// (the Papyrus script loader) says what the game was doing and what to check
// in place of "share this report". It names no mod and sets no likelihood.
void AddMechanismWithoutLead(const AnalysisResult& r, bool en, QuickAnswer& answer)
{
  if (!answer.suspect_mod.empty() || !r.signature_match.has_value()) {
    return;
  }
  const auto& sig = *r.signature_match;
  if (sig.scope != "mechanism" || sig.headline.empty() || sig.recommendations.empty()) {
    return;
  }
  answer.case_id = "known_mechanism";
  answer.headline = KindPhrase(answer.kind, en) + L" " + sig.headline + L" " + SuspectPhrase(Lead{}, en);
  answer.action = FirstSentenceWithoutTag(sig.recommendations.front());
  answer.why_not_certain = sig.why_not_certain;
}

// ADR-0029: a graphics driver error moments before the crash. The mod the
// crash names stays named, but it is the second thing to check: with the
// graphics device gone, whatever used it next crashed. Close in time is not
// proof, and the answer says so.
void AddGpuDriverErrorBeforeCrash(const EvidenceBuildContext& ctx, bool en, QuickAnswer& answer)
{
  if (!ctx.gpuDriverErrorSecBeforeCrash) {
    return;
  }
  const std::wstring seconds = std::to_wstring(*ctx.gpuDriverErrorSecBeforeCrash);
  const std::wstring& driver = ctx.gpuDriverErrorName;
  const std::wstring& mod = answer.suspect_mod;
  answer.action = en
    ? (L"First reinstall the graphics driver cleanly and undo any GPU overclock or undervolt: the driver logged an "
        L"error (" + driver + L") " + seconds + L" s before the crash." +
        (mod.empty() ? std::wstring{}
                     : (L" If it crashes in the same place again without a driver error, suspect " + mod + L" then.")))
    : (L"먼저 그래픽 드라이버를 깨끗이 다시 설치하고 GPU 오버클럭·언더볼트를 되돌려 보세요. 튕기기 " + seconds +
        L"초 전에 그래픽 드라이버 오류(" + driver + L")가 기록됐습니다." +
        (mod.empty() ? std::wstring{}
                     : (L" 드라이버 오류 없이도 같은 곳에서 또 튕기면 그때 " + mod + L"을(를) 의심하세요.")));
  answer.why_not_certain = en
    ? L"After a graphics driver error or reset the game's graphics device can be gone, and code that uses it, in any "
      L"mod, crashes next. Being close in time does not prove the driver error is the cause, though."
    : L"그래픽 드라이버가 오류를 내거나 재시작되면 게임의 그래픽 장치가 사라져, 그 뒤 그래픽을 쓰는 코드는 어느 모드의 것이든 "
      L"튕길 수 있습니다. 다만 시각이 가깝다는 것만으로 드라이버 오류가 원인이라고 단정할 수는 없습니다.";
}

}  // namespace

QuickAnswer BuildQuickAnswer(const AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx)
{
  const bool en = lang == i18n::Language::kEnglish;
  QuickAnswer answer;

  if (ctx.isFilteredCleanExit) {
    answer.kind = "clean_exit";
    answer.case_id = "clean_exit";
    if (r.clean_exit_filter_context == "late_recovery") {
      answer.headline = en ? L"An error was recorded, but the game kept running afterwards, so this is not counted as "
                             L"a crash."
                           : L"오류가 기록됐지만 게임이 그 뒤에도 계속 실행됐으므로 튕긴 것으로 보지 않습니다.";
      if (r.clean_exit_unhandled_signal_left_set) {
        // ADR-0032: the logger's record that the game did not handle it was
        // never withdrawn; a crash handler that held the thread for minutes
        // looks the same, and then the game closes much later.
        answer.action = en ? L"Nothing to do, unless the game closed with an error later in the same session; then this "
                             L"error may be why, so share this report when asking for help."
                           : L"같은 세션에서 나중에 게임이 오류로 꺼진 것이 아니라면 따로 할 일은 없습니다. 꺼졌다면 이 오류가 원인일 "
                             L"수 있으니 도움을 요청할 때 이 리포트를 공유하세요.";
      } else {
        answer.action = en ? L"Nothing to do, unless the game closed right after; then share this report when asking "
                             L"for help."
                           : L"그 직후 게임이 꺼진 것이 아니라면 따로 할 일은 없습니다. 꺼졌다면 도움을 요청할 때 이 리포트를 공유하세요.";
      }
    } else {
      answer.headline = en ? L"The game closed normally; this is not a crash."
                           : L"게임이 정상적으로 종료됐습니다(튕긴 것이 아닙니다).";
      answer.action = en ? L"Nothing to do: no mod is blamed for a normal exit."
                         : L"따로 할 일은 없습니다. 정상 종료에는 원인 모드를 지목하지 않습니다.";
    }
    return answer;
  }
  if (ctx.isForcedClose) {
    // ADR-0022: no lead and no "how it crashed" line; the detail is in the
    // report for mod authors.
    answer.kind = "forced_close";
    answer.case_id = "forced_close";
    answer.headline = ForcedCloseLead(r.forced_close, en) +
      (en ? L" Saves are usually unaffected." : L" 세이브에는 보통 영향이 없습니다.");
    answer.action = en ? L"Nothing to do." : L"따로 할 일은 없습니다.";
    return answer;
  }
  if (r.process_exit.detected) {
    using Initiator = ProcessExitInfo::Initiator;
    const auto& exit = r.process_exit;
    answer.kind = "process_exit_crash";
    answer.case_id = "process_exit_crash";
    if (exit.initiator == Initiator::kModule) {
      const auto caller = exit.initiator_mod.empty()
        ? exit.initiator_module
        : exit.initiator_mod + L" (" + exit.initiator_module + L")";
      answer.headline = en
        ? L"An error happened while the game was closing. The call to close it came from " + caller +
          L". It may have intercepted a request to quit."
        : L"게임이 종료되는 과정에서 오류가 났습니다. 종료를 호출한 곳은 " + caller +
          L"입니다. 다른 종료 요청을 가로챈 것일 수도 있습니다.";
      answer.action = en
        ? L"Check that mod's log, settings, and required versions. If it keeps happening, share this report."
        : L"그 모드의 로그와 설정, 필요한 버전을 확인해 보세요. 되풀이되면 이 리포트를 공유하세요.";
      return answer;
    }

    const std::wstring unexpectedExit = en
      ? L"If you closed the game yourself, there is nothing to do. If it closed on its own, share this report."
      : L"직접 껐다면 따로 할 일은 없습니다. 끄지 않았는데 꺼졌다면 이 리포트를 공유하세요.";
    const std::wstring existingSkyrim = en
      ? L"If a Skyrim window is already open, return to it or save and close it before restarting. "
        L"If there is no window but SkyrimSE.exe is still in Task Manager, end it there."
      : L"이미 켜진 스카이림 창이 있으면 그쪽으로 돌아가거나, 저장하고 끈 뒤 다시 켜세요. "
        L"창이 없는데 작업 관리자에 SkyrimSE.exe가 남아 있으면 그때 끝내세요.";
    if (exit.initiator == Initiator::kUnknown) {
      answer.headline = en
        ? L"An error happened while the game was closing. This dump does not show why it closed."
        : L"게임이 종료되는 도중에 난 오류입니다. 종료된 이유는 이 덤프만으로 알 수 없습니다.";
      answer.action = unexpectedExit;
      if (exit.during_startup) {
        answer.action += (en ? L" One possibility is that Skyrim was already running. "
                             : L" 다른 스카이림이 이미 켜져 있었을 수 있습니다. ") + existingSkyrim;
      }
    } else if (exit.during_startup) {
      answer.headline = en
        ? L"The game closed on its own during startup and hit an error while closing. This was not a crash during play."
        : L"게임이 켜지는 도중에 스스로 종료되면서 난 오류입니다. 플레이 중에 튕긴 CTD가 아닙니다.";
      answer.action = (en ? L"If Skyrim is already running, a second launch closes right away. "
                          : L"스카이림이 이미 켜져 있으면 새로 켠 게임은 바로 꺼집니다. ") + existingSkyrim +
        (en ? L" If it keeps happening, share this report when asking for help."
            : L" 되풀이되면 도움을 요청할 때 이 리포트를 공유하세요.");
    } else {
      answer.headline = en
        ? L"An error happened while the game was closing. This was not a crash during play. Saves are usually unaffected."
        : L"게임이 종료되는 과정에서 난 오류입니다. 플레이 중에 튕긴 CTD가 아닙니다. 세이브에는 보통 영향이 없습니다.";
      answer.action = unexpectedExit;
    }
    return answer;
  }
  if (ctx.isSlowShutdown) {
    // ADR-0035: no lead and no "how it crashed" line, as for a forced close.
    answer.kind = "slow_shutdown";
    answer.case_id = "freeze_after_quit";
    answer.headline = SlowShutdownLead(r.quit_before_freeze, en);
    answer.action = en
      ? L"Nothing to do. If closing the game takes minutes every time, share this report when you ask for help: it "
        L"shows what was still running while the game closed."
      : L"따로 할 일은 없습니다. 끌 때마다 몇 분씩 걸린다면, 게임이 닫히는 동안 무엇이 돌고 있었는지 이 리포트에 "
        L"나오니 도움을 요청할 때 공유해 주세요.";
    return answer;
  }
  if (ctx.isSnapshotLike && ctx.isManualCapture && ctx.wct && ctx.wct->has_capture &&
      ctx.wct->secondsSinceHeartbeat >= internal::kNotHangHeartbeatAgeSec) {
    // The game had stopped answering when the snapshot was taken, so "not a
    // freeze, nothing to do" would be wrong for a player who pressed the
    // hotkey on a stuck game; a game paused in the background looks the same.
    const std::wstring age = FormatDecimal(ctx.wct->secondsSinceHeartbeat, 0);
    answer.kind = "snapshot";
    answer.case_id = "manual_snapshot_unresponsive";
    answer.headline = en
      ? (L"This is a snapshot you took. The game had not responded for " + age + L" seconds when it was taken.")
      : (L"직접 찍은 스냅샷입니다. 찍을 당시 게임이 " + age + L"초 동안 응답하지 않았습니다.");
    answer.action = en
      ? L"If the game was stuck (a freeze or an endless loading screen), take the snapshot again while it is stuck and "
        L"its window is in front. If it was only paused or in the background, there is nothing to do."
      : L"게임이 멈춰 있었다면(프리징, 끝나지 않는 로딩) 게임 창을 앞에 둔 채 멈춘 상태에서 다시 찍어 주세요. 일시정지 중이었거나 "
        L"백그라운드였다면 따로 할 일은 없습니다.";
    return answer;
  }
  if (ctx.isSnapshotLike) {
    answer.kind = "snapshot";
    answer.case_id = ctx.isManualCapture ? "manual_snapshot" : "snapshot";
    answer.headline = en ? L"This is a snapshot, not a crash or a freeze." : L"스냅샷입니다(튕김이나 멈춤이 아닙니다).";
    answer.action = ctx.isManualCapture
      ? (en ? L"Nothing to do: this is a snapshot you took, and it does not mean anything is wrong by itself."
            : L"따로 할 일은 없습니다. 직접 찍은 스냅샷이라 그것만으로 문제가 있다는 뜻은 아닙니다.")
      : (en ? L"Nothing to do: a snapshot records the game's state and does not mean anything is wrong by itself."
            : L"따로 할 일은 없습니다. 스냅샷은 게임 상태를 남긴 기록이라 그것만으로 문제가 있다는 뜻은 아닙니다.");
    return answer;
  }

  // B's own dump says more than a Crash Logger log of it.
  if (r.second_fault_lead) {
    return SecondFaultAnswer(r, en);
  }
  if (r.crash_logger_later_crash) {
    return LaterCrashAnswer(r, en);
  }

  const bool freezePath = !ctx.hasModule && ctx.isHangLike && !r.hook_stub_race.detected;
  std::string kind = "unknown";
  if (freezePath) {
    kind = (r.freeze_analysis.state_id == "loader_stall_likely" || r.freeze_analysis.blackbox_context.loading_window)
      ? "loading"
      : "freeze";
  } else if (ctx.isCrashLike || ctx.hasModule || r.hook_stub_race.detected) {
    kind = "crash";
  } else if (ctx.isHangLike) {
    kind = "freeze";
  }

  // A known root cause with its own fix comes first, as in the summary.
  if (r.signature_match.has_value() && r.signature_match->scope == "root_cause" &&
      !r.signature_match->recommendations.empty()) {
    Lead lead;
    lead.case_id = "known_issue";
    QuickAnswer known = Finish(kind, lead, en);
    const auto level = r.signature_match->confidence_level == i18n::ConfidenceLevel::kUnknown
      ? i18n::ConfidenceLevel::kMedium
      : r.signature_match->confidence_level;
    known.likelihood = LikelihoodId(level);
    known.likelihood_text = LikelihoodText(level, en);
    // A signature may say it in its own words (a known freeze does).
    known.headline = KindPhrase(kind, en) + L" " +
      (!r.signature_match->headline.empty()
          ? r.signature_match->headline
          : (en ? L"It matches a known problem that has a known fix." : L"해결 방법이 알려진 문제와 일치합니다."));
    known.action = FirstSentenceWithoutTag(r.signature_match->recommendations.front());
    if (level != i18n::ConfidenceLevel::kHigh) {
      Lead doubt;
      doubt.doubt = Doubt::kKnownIssue;
      known.why_not_certain =
        !r.signature_match->why_not_certain.empty() ? r.signature_match->why_not_certain : WhyFor(doubt, kind, en);
    }
    if (freezePath) {
      AddFreezeObjectClue(r, en, known);
    } else {
      AddFaultInstructionClue(r, en, known);
    }
    return known;
  }

  if (r.hook_stub_race.detected) {
    const auto& race = r.hook_stub_race;
    Lead lead = ModLead(r, race.target_module, race.target_mod_name, i18n::ConfidenceLevel::kHigh);
    lead.case_id = "hook_stub_race";
    return Finish(kind, lead, en);
  }

  // ADR-0025: one save that keeps failing to load, in different places, says
  // more than the mods this one dump shows.
  if (ctx.isDamagedSaveSuspected && !freezePath) {
    Lead lead;
    lead.case_id = "damaged_save";
    QuickAnswer save = Finish(kind, lead, en);
    save.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
    save.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
    save.headline = KindPhrase(kind, en) + L" " + DamagedSaveLead(r.save_load, en);
    save.action = DamagedSaveAction(en);
    // Another save loading fine leans further toward this save, but a mod may
    // still fail only on its data.
    const std::wstring otherLoaded = OtherSaveLoadedSentence(r.save_load, en);
    save.why_not_certain = !otherLoaded.empty()
      ? (otherLoaded + (en ? L" A mod may still fail only on this save's data, so it is not certain."
                           : L" 그래도 어떤 모드가 이 세이브의 데이터에서만 실패하는 것일 수 있어 단정할 수는 없습니다."))
      : (en ? L"There is no record of another save loading fine, so whether only this save fails is not known."
            : L"다른 세이브를 정상적으로 불러온 기록이 없어서, 이 세이브에서만 실패하는지는 알 수 없습니다.");
    AddFaultInstructionClue(r, en, save);
    return save;
  }

  if (!freezePath) {
    QuickAnswer crash = Finish(kind, CrashLead(r, ctx), en);
    // A driver error moments before the crash comes first (ADR-0029); a
    // mechanism headline would not fit its action.
    if (!ctx.gpuDriverErrorSecBeforeCrash) {
      AddMechanismWithoutLead(r, en, crash);
    }
    AddFaultInstructionClue(r, en, crash);
    AddGpuDriverErrorBeforeCrash(ctx, en, crash);
    return crash;
  }

  const Lead lead = FreezeLead(r, ctx);
  QuickAnswer freeze = Finish(kind, lead, en);
  if (lead.case_id == "engine_spin_nan") {
    const auto& mods = r.engine_spin.call_path_modules;
    std::wstring callPath;
    for (const auto& mod : mods) {
      callPath += (callPath.empty() ? L"" : L", ") + mod;
    }
    freeze.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
    freeze.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
    freeze.headline = KindPhrase(freeze.kind, en) +
      (en ? L" A value the game was calculating became NaN (not a number), so the engine kept repeating the same "
            L"calculation and froze."
          : L" 게임 계산 값이 숫자가 아닌 값(NaN)이 되어, 엔진이 같은 계산을 끝없이 반복하다 멈췄습니다.");
    freeze.action = en
      ? (L"Check the mods you recently added or updated that change combat, animation, AI/pathing or how actors move: "
          L"disable them one at a time and see whether the freeze stops." +
          (callPath.empty() ? std::wstring{}
                            : (L" The mods seen on the stuck task (" + callPath +
                                L") only called into the game there, so there is no need to remove them for this.")))
      : (L"최근에 추가하거나 업데이트한 모드 중 전투, 애니메이션, AI/길찾기, 캐릭터 움직임을 바꾸는 모드를 하나씩 꺼 보며 "
          L"멈춤이 사라지는지 확인해 보세요." +
          (callPath.empty() ? std::wstring{}
                            : (L" 멈춘 작업에서 함께 보인 모드(" + callPath +
                                L")는 게임 기능을 불렀을 뿐이라 이것 때문에 뺄 필요는 없습니다.")));
    freeze.why_not_certain = en
      ? L"The endless loop on a NaN value is seen directly in the dump, but which mod produced that value is not."
      : L"NaN 값으로 끝없이 반복한 것은 덤프에서 직접 보이지만, 그 값을 어느 모드가 만들었는지는 보이지 않습니다.";
  }
  if (lead.case_id == "engine_lock_deadlock") {
    freeze.likelihood = LikelihoodId(i18n::ConfidenceLevel::kMedium);
    freeze.likelihood_text = LikelihoodText(i18n::ConfidenceLevel::kMedium, en);
    freeze.headline = KindPhrase(freeze.kind, en) +
      (en ? L" Game threads got stuck waiting on the game engine's own locks and could never go on (a deadlock)."
          : L" 게임 스레드들이 게임 엔진 자체 잠금을 기다리다 더 진행하지 못하고 멈췄습니다(교착 상태).");
    freeze.action = en
      ? L"No mod is shown to have caused this, so do not remove mods only because they appear in this report. If it "
        L"keeps happening, look for an engine fix mod for freezes like this one for your game version, and share this "
        L"report when asking for help."
      : L"어느 모드가 일으켰다는 근거는 없으니, 이 리포트에 보인다는 이유만으로 모드를 빼지는 마세요. 계속 반복되면 지금 게임 "
        L"버전에서 이런 프리징을 고치는 엔진 수정 모드가 있는지 찾아보고, 도움을 요청할 때 이 리포트를 공유하세요.";
    freeze.why_not_certain = en
      ? L"The threads waiting on each other are seen directly in the dump, but what made them take the locks in that "
        L"order is not."
      : L"스레드들이 서로를 기다린 것은 덤프에서 직접 보이지만, 무엇 때문에 그 순서로 잠금을 잡게 됐는지는 보이지 않습니다.";
  }
  if (r.modal_dialog_wait.detected) {
    const auto& modal = r.modal_dialog_wait;
    const std::wstring title = modal.dialog_title.empty() ? std::wstring{} : (L"(\"" + modal.dialog_title + L"\")");
    const bool named = lead.doubt == Doubt::kModalNamed;
    std::wstring opener;
    if (named) {
      opener = L" " + SuspectPhrase(lead, en);
    } else if (lead.type != LeadType::kNone) {
      opener = en ? (L" Window opened by: " + Display(lead)) : (L" 창을 띄운 모드: " + Display(lead));
    } else if (const auto files = DescribeDialogNamedFiles(modal, en); !files.empty()) {
      opener = L" " + files;
    }
    freeze.headline = KindPhrase(freeze.kind, en) +
      (en ? (L" It is waiting for an error window it opened" + (title.empty() ? title : L" " + title) +
              L" to be closed.")
          : (L" 게임이 띄운 오류 창" + title + L"이 닫히기를 기다리고 있습니다.")) +
      opener;
    const bool versionIssue = !modal.address_library_issue.empty();
    if (modal.address_library_issue == "address_library_missing") {
      // The file the window asks for is missing: installing it is the fix,
      // not updating or disabling the mod that said so.
      const std::wstring who = named ? lead.name : (en ? std::wstring(L"the mod named in the window") : std::wstring(L"창에 적힌 모드"));
      freeze.action = en
        ? (L"Install or update Address Library for SKSE Plugins for your game version (the error window says its file "
            L"was not found). If it is already installed, " + who +
            L" was built for the other edition (SE 1.5.97 or AE 1.6+): install its matching file.")
        : (L"지금 게임 버전용 Address Library for SKSE Plugins를 설치하거나 업데이트하세요(오류 창은 그 파일을 찾지 못했다는 "
            L"내용입니다). 이미 설치되어 있다면 " + who + L"이(가) 다른 판(SE 1.5.97 / AE 1.6 이상)용이니 맞는 파일로 바꾸세요.");
    } else if (named) {
      freeze.action = modal.named_module_version_issue
        ? (en ? (L"Update " + lead.name + L" to a version made for your game version, or disable it (see what the "
                  L"error window says).")
              : (lead.name + L"을(를) 지금 게임 버전에 맞는 버전으로 업데이트하거나 끄세요(오류 창에 적힌 내용 참고)."))
        : (en ? (L"Follow what the error window says (it may be behind the game window), or update or disable " +
                  lead.name + L".")
              : (L"게임이 띄운 오류 창(게임 창 뒤에 있을 수 있음)에 적힌 내용을 따르거나, " + lead.name +
                  L"을(를) 업데이트하거나 끄세요."));
    } else {
      freeze.action = versionIssue
        ? (en ? L"Read the window the game showed (it may be behind the game window): it says the mod named there does "
                L"not support your game version, so update that mod or disable it."
              : L"게임이 띄운 오류 창(게임 창 뒤에 있을 수 있음)을 읽어 보세요. 창에 적힌 모드가 지금 게임 버전을 지원하지 않는다는 "
                L"내용이니, 그 모드를 업데이트하거나 끄세요.")
        : (en ? L"Read the window the game showed (it may be behind the game window); it usually names the mod with the "
                L"problem."
              : L"게임이 띄운 오류 창(게임 창 뒤에 있을 수 있음)을 읽어 보세요. 보통 어떤 모드가 왜 문제인지 적혀 있습니다.");
    }
  }
  AddFreezeObjectClue(r, en, freeze);
  return freeze;
}

void MarkSecondFaultDumpAnswer(QuickAnswer& answer, bool en)
{
  const std::wstring note = en
    ? L"This is the separate dump of an exception that reached the top-level exception filter unhandled while "
      L"Tullius was checking an earlier exception."
    : L"이 덤프는 Tullius가 앞선 예외를 확인하던 동안 처리되지 않은 채 최상위 예외 필터에 닿은 예외의 보조 덤프입니다.";
  const auto kind = KindPhrase(answer.kind, en);
  if (answer.headline.starts_with(kind)) {
    answer.headline.insert(kind.size(), L" " + note);
  } else {
    answer.headline = answer.headline.empty() ? note : note + L" " + answer.headline;
  }
}

}  // namespace skydiag::dump_tool::internal
