// The quick answer (QuickAnswer.h): the lead the summary sentence follows,
#include "AnalyzerInternals.h"
// said in everyday words for players. It mirrors the branch order of
// BuildSummarySentence so both name the same mod, and it reads the finished
// candidates and confidence without changing them.

#include "ModNames.h"
#include "EvidenceBuilderPrivate.h"
#include "EvidenceBuilderQuickAnswerLead.h"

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

namespace skydiag::dump_tool::internal::quick_answer {

static bool IsPluginFileName(std::wstring_view name)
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
static std::wstring ModNameForModule(const AnalysisResult& r, std::wstring_view file)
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

static Lead CandidateLead(const AnalysisResult& r, const ActionableCandidate& candidate)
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

static Lead SuspectLead(const AnalysisResult& r, const SuspectItem& suspect, i18n::ConfidenceLevel level)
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

static std::wstring CandidateName(const ActionableCandidate& candidate)
{
  if (!candidate.mod_name.empty()) {
    return candidate.mod_name;
  }
  return !candidate.display_name.empty() ? candidate.display_name : candidate.module_filename;
}

// The module of a null_jump's decoded call (ADR-0019: the call is proven).
static std::wstring NullCallSiteModule(const AnalysisResult& r)
{
  return r.fault_instruction.verdict == "null_jump" ? FaultCallSiteModule(r) : std::wstring{};
}

// The module of the frame right under a null_jump's fault address: the walk
// resumes at the return address on top of the stack (ADR-0019). A call put it
// there, or the module it called went to null by a tail jump, so it is the
// caller or the caller's caller. Empty when the stack does not start that way.
static std::wstring NullFrameModule(const AnalysisResult& r)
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

static void SetDoubtForCrash(const AnalysisResult& r, Lead& lead)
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
  const SuspectItem* nonHookSuspect = FirstActionableSuspect(r);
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
  const bool topBackedByFrame = top && CandidateBackedByCrashLoggerFrame(r, *top);
  const bool topHasFrame = top && CandidateHasFamily(*top, "crash_logger_frame");
  const auto conflictLead = [&]() {
    Lead lead = CandidateLead(r, *top);
    lead.doubt = Doubt::kConflict;
    lead.conflict_name = CandidateName(*second);
    return lead;
  };

  Lead lead;
  if (ctx.hasModule && !ctx.isSystem && !ctx.isGameExe && ctx.isHookFramework) {
    const bool topIsActionableDll = top && IsActionableDllCandidate(r, *top);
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
      if (IsCrashLoggerModuleName(r.fault_module_filename)) {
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

// An error the driver logged around the freeze backs the lead up. Medium at
// most: a graphics mod can be what made the driver fail.
static Lead GpuLead(std::wstring_view driver, i18n::ConfidenceLevel level, const EvidenceBuildContext& ctx)
{
  Lead lead;
  lead.type = LeadType::kGpuDriver;
  lead.case_id = "gpu_driver";
  lead.name = ctx.en ? L"the graphics driver" : L"그래픽 드라이버";
  lead.file = BaseName(driver);
  lead.level = ctx.gpuDriverErrorNearFreeze ? i18n::ConfidenceLevel::kMedium : level;
  lead.doubt = Doubt::kGpu;
  return lead;
}

// Another mod in the same deadlock as the lead's (ADR-0054); empty when there is
// none. Hook frameworks are on many threads, so they are not worth a second name.
static std::wstring OtherModInDeadlock(const AnalysisResult& r, const Lead& lead)
{
  for (const auto& cycle : r.wait_cycle.cycles) {
    const auto isLead = [&](const WaitCycleThread& thread) { return SameFile(thread.module_filename, lead.file); };
    if (std::ranges::none_of(cycle, isLead)) {
      continue;
    }
    for (const auto& thread : cycle) {
      if (!isLead(thread) && !thread.call_path_only && IsModModule(r, thread.module_filename) &&
          !minidump::IsKnownHookFramework(thread.module_filename)) {
        return ModLead(r, thread.module_filename, thread.mod_name, i18n::ConfidenceLevel::kLow).name;
      }
    }
  }
  return {};
}

// The freeze branches of BuildSummarySentence, in the same order.
Lead FreezeLead(const AnalysisResult& r, const EvidenceBuildContext& ctx)
{
  const bool en = ctx.en;
  const SuspectItem* suspect = FindFreezeDisplaySuspect(r, ctx);
  const SuspectItem* nonHookSuspect = FirstActionableSuspect(r);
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
    const bool deadlock = r.freeze_analysis.state_id == "deadlock_likely";
    const bool nameSuspect = suspect && !SuspectsAreMainThreadCallPath(r);
    if (nameSuspect && IsModModule(r, suspect->module_filename)) {
      if (!r.suspects_from_stackwalk) {
        // The stack walk named no module, so the suspect is from the pointer
        // scan: only seen nearby, at Low, as in the last branch below.
        lead = SuspectLead(r, *suspect, i18n::ConfidenceLevel::kLow);
        lead.doubt = Doubt::kNearbyOnly;
      } else {
        lead = SuspectLead(r, *suspect, suspectLevel(*suspect));
        lead.doubt = deadlock ? Doubt::kDeadlock : Doubt::kFreezeRunning;
        if (deadlock) {
          lead.conflict_name = OtherModInDeadlock(r, lead);
        }
      }
    } else if (deadlock && !r.wait_cycle.cycles.empty()) {
      // No mod is named: the deadlocked threads had none to suspect
      // (BuildQuickAnswer says so in its own words).
      lead.case_id = "deadlock";
    }
    return lead;
  }
  if (owner.tid != 0u) {
    const auto level = owner.confirmed ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
    if (IsLockOwnerInGraphicsStack(owner)) {
      return GpuLead(owner.top_module, level, ctx);
    }
    if (IsModModule(r, owner.top_module) && !minidump::IsKnownHookFramework(owner.top_module)) {
      lead = ModLead(r, owner.top_module, owner.top_mod_name, level);
      lead.case_id = "lock_owner";
      lead.doubt = Doubt::kFreezeRunning;
    }
    return lead;
  }
  if (IsBystanderWait(wait) && (r.suspects_from_main_thread || r.suspects.empty() || HasBlockedGameThread(wait))) {
    if (IsInGraphicsDriver(wait)) {
      lead = GpuLead(wait.waiting_module, i18n::ConfidenceLevel::kLow, ctx);
      if (wait.kind == "graphics_driver_running") {
        lead.doubt = Doubt::kGpuRunning;
      }
      return lead;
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
      return GpuLead(L"", i18n::ConfidenceLevel::kLow, ctx);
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

}  // namespace skydiag::dump_tool::internal::quick_answer
