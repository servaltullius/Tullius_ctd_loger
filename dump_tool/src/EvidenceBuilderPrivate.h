#pragma once

// Private header shared by EvidenceBuilder translation units.
// Not part of the public API; only used inside dump_tool.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Analyzer.h"
#include "CandidateConsensus.h"
#include "GpuDriverLog.h"
#include "PapyrusCall.h"
#include "WctTypes.h"
#include "Utf.h"
#include "TextFormat.h"

namespace skydiag::dump_tool::internal {

// ADR-0034: a candidate whose only execution clue is the raw stack scan (the
// stack walk named no suspect), with at most history or resource ownership
// next to it, was only seen near the crash in memory.
inline bool CandidateFromStackScanOnly(const AnalysisResult& r, const ActionableCandidate& candidate)
{
  if (r.suspects_from_stackwalk || !CandidateHasFamily(candidate, "actionable_stack")) {
    return false;
  }
  return std::all_of(candidate.supporting_families.begin(), candidate.supporting_families.end(),
    [](const std::string& family) {
      return family == "actionable_stack" || family == "history_repeat" || family == "resource_provider";
    });
}

using WctInfo = WctFreezeSummary;

struct CaptureType
{
  bool name_hang = false;
  bool crash_like = false;
  bool hang_like = false;
  bool snapshot_like = false;
  bool manual_capture = false;
  bool wct_suggests_hang = false;
  std::optional<WctInfo> wct;
};

CaptureType ClassifyCapture(const AnalysisResult& r);

struct HitchSummary
{
  std::uint32_t count = 0;
  std::uint64_t maxMs = 0;
  std::uint64_t p95Ms = 0;
};

enum class InputOrigin { kNone, kEventCaller, kSpellSource, kCastingSpell, kEffectMesh };

struct EvidenceBuildContext
{
  bool en = false;

  bool hasException = false;
  bool isFilteredCleanExit = false;
  // ADR-0022: a crash right after the player asked the game to close. Still
  // crash-like (the analysis stays for mod authors), but never called a CTD.
  bool isForcedClose = false;
  // ADR-0035: a freeze after the game's quit flag: its shutdown took long.
  bool isSlowShutdown = false;
  bool isCrashLike = false;
  bool isHangLike = false;
  bool isSnapshotLike = false;
  bool isManualCapture = false;
  std::optional<SuspectItem> mainThreadWaiter;
  // ADR-0025: SaveLoadSuggestsDamagedSave, for a crash.
  bool isDamagedSaveSuspected = false;
  // ADR-0029: a crash within kGpuDriverErrorNearCrashSec of a graphics driver
  // error (LastGpuDriverProblemBefore); not for an error of a game being
  // closed. Its seconds and "nvlddmkm 153".
  std::optional<std::uint64_t> gpuDriverErrorSecBeforeCrash{};
  std::wstring gpuDriverErrorName;
  // The driver error nearest to a freeze (GpuDriverProblemNearFreeze); not for
  // a slow shutdown.
  std::optional<GpuDriverFreezeProblem> gpuDriverErrorNearFreeze{};

  bool hasModule = false;
  // Also true for a GPU vendor tool or overlay (externalSoftware names it).
  bool isSystem = false;
  std::wstring externalSoftware;
  bool isGameExe = false;
  bool isHookFramework = false;

  bool wctSuggestsHang = false;

  // The lead's inputs, set once after the candidates (EvidenceBuilder.cpp) so
  // the evidence, the checklist, the summary sentence and the quick answer
  // read the same values. A candidate's Tullius-callstack-alone test is
  // ActionableCandidate::standalone_callstack, set at the same point.
  // IsWeakFaultLocationOnlySuspect.
  bool weakFaultLocationSuspect = false;
  // IsWeakFaultLocationActionableCandidate for actionable_candidates[0].
  bool weakFaultLocationTopCandidate = false;
  // That candidate also has the stack walk: Crash Logger's frame and the
  // stack both land in the fault DLL. Medium when the stack is strong
  // (BuildActionableCandidates), so the outputs do not call it a lone clue.
  bool weakFaultLocationTopCandidateWithStack = false;
  InputOrigin inputOrigin = InputOrigin::kNone;
  std::wstring directCaller;  // adjacent on the faulting thread, even when the ranking stays put
  std::wstring spellSource;
  std::wstring effectMesh;
  std::optional<PapyrusNativeCall> papyrusCall;  // explains the crash; never changes the ranking

  HitchSummary hitch{};
  std::optional<WctInfo> wct{};
  std::wstring suspectBasis;
};

// ConfidenceText is now defined in I18nCore.h as i18n::ConfidenceText.
// It's found automatically via ADL when called with i18n::Language/ConfidenceLevel arguments.

// printf's "%.*f" without a fixed buffer: a value read from the dump (a WCT
// heartbeat age of 1e308) can be hundreds of digits long.
std::wstring FormatDecimal(double value, int decimals);
// "12 seconds" / "84 minutes" (Korean: "12초" / "84분").
std::wstring DescribeDuration(double seconds, bool en);
bool CrashLoggerShowsLaterCrash(const AnalysisResult& r, bool nameHang);
std::wstring CrashLoggerLaterCrashInterval(const AnalysisResult& r, bool en);
std::wstring CrashLoggerLaterCrashDetails(const AnalysisResult& r, bool en);
// ADR-0036 addendum: the exception that reached the top-level filter while
// this dump's exception was being checked (B) has its own dump beside this
// one and ended the game: this dump holds an earlier exception. Set on
// r.second_fault_lead once the capture kind is known.
bool SecondFaultEndedGame(const AnalysisResult& r, const EvidenceBuildContext& ctx, bool nameHang);
// The paired Crash Logger log shows a later crash (CrashLoggerShowsLaterCrash)
// that is not B: the lead names both.
bool CrashLoggerShowsAnotherCrash(const AnalysisResult& r);
// That crash as "<location>, thread <tid>".
std::wstring AnotherCrashLabel(const AnalysisResult& r, bool en);
// "on the same thread" / "on another thread" for B; empty when this dump's
// thread is not known.
std::wstring SecondFaultThread(const AnalysisResult& r, bool en);
// "about 4 seconds" from B's record; empty when its time is not known.
std::wstring SecondFaultInterval(const AnalysisResult& r, bool en);
// Where B was: its module and offset in this dump, else its address.
std::wstring SecondFaultLocation(const AnalysisResult& r);
// The conclusion's lead when r.second_fault_lead (after its tag).
std::wstring SecondFaultLeadDetails(const AnalysisResult& r, bool en);
// Crash Logger's top modules other than the fault module and the SKSE runtime
// (the path plugin tasks take): DLLs worth comparing with the fault module.
bool IsNearbyProbableDll(const AnalysisResult& r, std::wstring_view module, std::wstring_view faultLower);
bool HasNearbyProbableDll(const AnalysisResult& r);
// The game state the blackbox recorded at the capture (open menus, a long
// pause before it), as sentences; empty when there is nothing to say.
std::wstring DescribeGameStateAtCapture(const BlackboxFreezeSummary& blackbox, bool en);

std::optional<std::wstring> TryExplainExceptionInfo(const AnalysisResult& r, bool en);

std::optional<WctInfo> TrySummarizeWct(std::string_view utf8);
HitchSummary ComputeHitchSummary(const std::vector<EventRow>& events);
HitchSummary ComputeHitchSummaryInRange(const std::vector<EventRow>& events, double fromMs, double toMs);

bool IsKeyResourceKind(std::wstring_view kind);
std::optional<double> FindLastEventTimeMsByType(const std::vector<EventRow>& events, std::uint16_t type);
std::optional<double> InferCaptureAnchorMs(const AnalysisResult& r);
std::optional<double> InferHeartbeatAgeFromResultSec(const AnalysisResult& r);

std::wstring FormatResourceHitLine(const ResourceRow& rr, double anchorMs);
std::vector<const ResourceRow*> FindResourcesNearAnchor(
  const std::vector<ResourceRow>& resources,
  double anchorMs,
  double windowBeforeMs,
  double windowAfterMs);
std::vector<std::wstring> InferProviderScoresFromResources(const std::vector<const ResourceRow*>& hits);
std::vector<std::wstring> InferPerfSuspectsFromResourceCorrelation(
  const std::vector<EventRow>& events,
  const std::vector<ResourceRow>& resources);
// Appended to evidence naming MO2 providers that were read from disk at
// analysis time instead of captured with the dump (audit F05); empty otherwise.
std::wstring Mo2ProvidersCaveat(const AnalysisResult& r, bool en);
// Provider-based evidence is not trusted beyond kLow without the crash-time profile.
i18n::ConfidenceLevel CapForMo2ProvidersSource(const AnalysisResult& r, i18n::ConfidenceLevel level);

std::wstring BuildPreFreezeContextLine(const std::vector<EventRow>& events, bool en);

// The most relevant Crash Logger object ref that can name a culprit plugin.
// Cells and worldspaces only say where the player was, so they are skipped
// here as they are for candidates and history; evidence still lists them.
// None from a log that may be another crash's (crash_logger_pairing_ambiguous).
const AnalysisResult::CrashLoggerModReference* FirstCulpritObjectRef(const AnalysisResult& r);

// ADR-0019: the CPU was sent to run code where there is none (null_jump /
// bad_jump). The fault address is then in no module because there is no code
// there, not because the dump lacks the module list.
bool FaultIsJumpToNoCode(const AnalysisResult& r);

// A jump into memory that had been freed (target_state "freed"), such as a
// hook stub a plugin removed while another one still held its address as the
// original function (the 2026-10 exit crashes, called from PrismaUI.dll). The
// caller only used that address, and the dump does not show who freed it, so
// the caller is no suspect on that alone (as with ADR-0016's hook stubs).
bool FaultJumpedIntoFreedCode(const AnalysisResult& r);
// The module of the decoded call site ("PrismaUI.dll" of "PrismaUI.dll+0x59ce2"),
// or empty.
std::wstring FaultCallSiteModule(const AnalysisResult& r);

// The blackbox saw a save or cell finish loading in this session, so the game
// got past loading its plugins (and their masters) at startup.
bool GameReachedWorld(const AnalysisResult& r);
// The plugin_rules.json diagnosis for missing masters, if it fired.
const PluginRuleDiagnosis* FindMissingMasterDiagnosis(const AnalysisResult& r);

// A mod that hooks the game in many places, so that being on a stack says little
// of it. Not when the game had called it for a console command of its own
// (ADR-0050): then it was at work itself.
bool SeenAsHookFramework(const AnalysisResult& r, std::wstring_view file);
// True if a suspect is neither seen as a hook framework, a system DLL, nor the game exe.
bool IsActionableSuspect(const AnalysisResult& r, const SuspectItem& s);
const SuspectItem* FirstActionableSuspect(const AnalysisResult& r);
// A direct main-thread hook waiter leads the general freeze branch.
// Otherwise use the top freeze suspect. If it is a passive hook from the pointer scan,
// use the first actionable suspect instead, as in AddStackSignals. Null if none.
const SuspectItem* FindFreezeDisplaySuspect(const AnalysisResult& r, const EvidenceBuildContext& ctx);
const SuspectItem* FindStackSuspectForModule(const AnalysisResult& r, std::wstring_view filename);
i18n::ConfidenceLevel QuickAnswerConfidenceLevel(std::string_view likelihood);

inline bool IsFreezeWithNonModuleCause(const QuickAnswer& answer)
{
  return (answer.kind == "freeze" || answer.kind == "loading") &&
    (answer.suspect_file.empty() || answer.case_id == "gpu_driver");
}

inline bool IsFreezeWithModuleCause(const QuickAnswer& answer)
{
  return (answer.kind == "freeze" || answer.kind == "loading") &&
    !IsFreezeWithNonModuleCause(answer);
}
// The mod DLL a modal dialog names: "SmoothCam (SmoothCam.dll)" or the file.
std::wstring DialogNamedModuleDisplay(const ModalDialogWaitInfo& modal);
// When the dialog names no single loaded mod DLL: the DLL names it does give,
// as one plain sentence (several loaded ones, or ones the game did not load);
// empty when it names none.
std::wstring DescribeDialogNamedFiles(const ModalDialogWaitInfo& modal, bool en);
// minidump::IsSystemishModuleAt for a module known here only by file name (an
// actionable candidate): the path is taken from the dump's fault module or a
// stack suspect of that name, so an ENB/ReShade d3d11.dll in the game folder
// stays a mod.
bool DumpModuleIsSystemish(const AnalysisResult& r, std::wstring_view filename);
// Returns the candidate that actually conflicts with candidates[0] (preferring
// another conflicting candidate, then the strongest candidate matching
// candidates[0].conflicting_families, falling back to candidates[1]).
const ActionableCandidate* FindConflictPeer(const std::vector<ActionableCandidate>& candidates);
// The grade a crash answer gives a callstack suspect: that of its actionable
// candidate (FindActionableCandidateForModule) when there is one, else the
// suspect's own, Medium when unknown. The quick answer, the summary sentence,
// the report's suspect line and the candidate list then agree on one grade
// whichever branch names the suspect (a null call has no fault module).
i18n::ConfidenceLevel CrashSuspectLevel(const AnalysisResult& r, const SuspectItem& suspect);
// The candidate is that module (file names compared without case).
bool SameFile(std::wstring_view a, std::wstring_view b);
bool CandidateBackedByCrashLoggerFrame(const AnalysisResult& r, const ActionableCandidate& candidate);
bool IsActionableDllCandidate(const AnalysisResult& r, const ActionableCandidate& candidate);
bool CandidateMatchesModule(const ActionableCandidate& candidate, std::wstring_view module);
// Which Crash Logger frame backs the candidate, for the summary sentence and
// the recommendations ("Crash Logger 프레임(DLL 안에서 바로 난 예외)").
std::wstring DescribeCrashLoggerFrameSupport(const AnalysisResult& r, const ActionableCandidate& candidate, bool en);
// One signal family's name in the summary, the checklist and the share text
// ("Crash Logger 프레임"), and a candidate's families joined with " + ".
std::wstring DescribeCandidateFamily(std::string_view familyId, bool en);
std::wstring JoinCandidateFamilies(const ActionableCandidate& candidate, bool en);
// The candidate rests on the Tullius callstack alone: a real stack walk (not
// the pointer scan) put it first with Medium weight (policy::kStackWeightForMedium), and no Crash Logger
// frame or object ref, nearby resource or thread group backs it. History and
// first-chance context do not count toward that weight.
bool CandidateHasStandaloneCallstackSupport(const AnalysisResult& r, const ActionableCandidate& candidate);
// Where a fault outside the mods happened, for the summary sentences:
// "a Windows system DLL", or "external software (NVIDIA, NvTelemetryBridge64.dll)".
std::wstring FaultPlace(const AnalysisResult& r, const EvidenceBuildContext& ctx);
bool IsWeakFaultLocationOnlySuspect(const AnalysisResult& r, const EvidenceBuildContext& ctx);
bool IsWeakFaultLocationActionableCandidate(
  const AnalysisResult& r,
  const ActionableCandidate& candidate,
  const EvidenceBuildContext& ctx);

// ADR-0022: "Alt+F4로 게임을 강제 종료하는 과정에서 난 오류입니다. 플레이 중에 튕긴
// CTD가 아닙니다." / "This error happened while you force-quit the game
// (Alt+F4). It is not a crash during play.", by the close request's kind.
std::wstring ForcedCloseLead(const ForcedCloseInfo& forcedClose, bool en);

// ADR-0035: "게임 종료(메뉴의 종료나 콘솔 qqq)를 고른 뒤 게임이 꺼지는 데 오래 걸린
// 것입니다. 플레이 중 멈춘 프리징이 아닙니다.", by the quit's kind.
std::wstring SlowShutdownLead(const QuitBeforeFreezeInfo& quit, bool en);

// ADR-0025: the capture came while loading a save that failed to load before,
// it and the earlier ones failed in at least two places (crash buckets), and
// no other save failed to load since: that save's data may be damaged.
bool SaveLoadSuggestsDamagedSave(const SaveLoadInfo& saveLoad);
// "같은 세이브(Save76_...)를 불러오다 이번까지 2번 튕기거나 멈췄고, 난 곳이 2곳으로 서로
// 달랐습니다. ..." / "Loading the same save (...) has crashed or frozen 2 times so far, ..."
std::wstring DamagedSaveLead(const SaveLoadInfo& saveLoad, bool en);
// What to do about it: load an earlier save, and what either outcome means.
std::wstring DamagedSaveAction(bool en);
// ADR-0025 (2026-11-06): "다른 세이브(Save75)는 11/01 16:25에 정상적으로 열렸습니다." /
// "Another save (Save75) loaded fine at 11/01 16:25." (local time), or "earlier in
// this game session"; empty when no other save is known to have loaded.
std::wstring OtherSaveLoadedSentence(const SaveLoadInfo& saveLoad, bool en);

// Split parts of BuildEvidenceAndSummaryImpl.
void BuildActionableCandidates(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void PrioritizeInputOrigin(AnalysisResult& r, i18n::Language lang, EvidenceBuildContext& ctx);
void BuildEvidenceItems(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
void BuildRecommendations(AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
std::wstring BuildSummarySentence(const AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
// The lead BuildSummarySentence follows, in everyday words (QuickAnswer.h).
// "A Papyrus script called a function in X.dll, and the crash occurred inside
// it ... The script may have passed None."
std::wstring DescribePapyrusCall(const AnalysisResult& r, const PapyrusNativeCall& call, bool en);
// ADR-0050: the console command the game was carrying out; empty without one.
std::wstring DescribeConsoleCommand(const AnalysisResult& r, bool en);
// The quick answer's action when system commit was near its limit and the
// answer has nothing better (ADR-0012).
std::wstring MemoryShortageAction(bool en);
QuickAnswer BuildQuickAnswer(const AnalysisResult& r, i18n::Language lang, const EvidenceBuildContext& ctx);
// A second-fault dump's quick answer says first what the dump is (ADR-0036 addendum).
void MarkSecondFaultDumpAnswer(QuickAnswer& answer, bool en);
// The player saw a freeze, not a crash to the desktop (ADR-0055). False, and
// nothing changed, for an answer that does not say that the game crashed.
bool MarkFreezeInHandlerAnswer(QuickAnswer& answer, bool en);

}  // namespace skydiag::dump_tool::internal
