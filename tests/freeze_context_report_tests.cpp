// Freeze reports from the main thread's wait and the blackbox game state
// (ADR-0009), shaped like the user's real freezes: the main thread
// sleep-waiting inside the engine with the Console open, a wait inside the
// NVIDIA driver, and a freeze right after an 84-minute pause.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "Analyzer.h"
#include "AnalyzerInternals.h"
#include "AnalyzerPipeline.h"
#include "EvidenceBuilder.h"
#include "NextAction.h"
#include "OutputWriterPipeline.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiagStringUtil.h"
#include "Utf.h"

namespace {

using skydiag::dump_tool::AnalysisResult;
using skydiag::dump_tool::BuildEvidenceAndSummary;
using skydiag::dump_tool::EventRow;
using skydiag::dump_tool::SelectNextActionIndex;
using skydiag::dump_tool::WideToUtf8;
namespace i18n = skydiag::dump_tool::i18n;

void Require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool Contains(const std::wstring& text, std::wstring_view part)
{
  return text.find(part) != std::wstring::npos;
}

bool AnyStartsWith(const std::vector<std::wstring>& lines, std::wstring_view prefix, std::wstring_view part = L"")
{
  for (const auto& line : lines) {
    if (line.rfind(prefix, 0) == 0 && Contains(line, part)) {
      return true;
    }
  }
  return false;
}

// Menu and module names are packed into b/c/d like the plugin writes them.
EventRow Event(skydiag::EventType type, double tMs, std::string_view name = {}, std::uint64_t a = 0)
{
  EventRow row{};
  row.t_ms = tMs;
  row.type = static_cast<std::uint16_t>(type);
  row.a = a;
  char buf[24]{};
  std::memcpy(buf, name.data(), std::min<std::size_t>(name.size(), 23));
  std::memcpy(&row.b, buf, 8);
  std::memcpy(&row.c, buf + 8, 8);
  std::memcpy(&row.d, buf + 16, 8);
  return row;
}

void TestBlackboxGameState()
{
  using skydiag::EventType;
  const std::vector<EventRow> events = {
    Event(EventType::kLoadEnd, 1000.0),
    Event(EventType::kMenuOpen, 2000.0, "TweenMenu"),
    Event(EventType::kMenuClose, 3000.0, "TweenMenu"),
    Event(EventType::kMenuOpen, 4000.0, "Console"),
    Event(EventType::kMenuOpen, 4000.0, "Cursor Menu"),  // overlay, not a game menu
    Event(EventType::kPerfHitch, 5061700.0, {}, 5057699),  // 84 minutes
    Event(EventType::kPerfHitch, 5068500.0, {}, 6844),
  };
  const auto state = skydiag::dump_tool::internal::BuildBlackboxFreezeSummary(events, false);
  Require(state.open_menus == std::vector<std::wstring>{ L"Console" }, "only game menus still open are listed");
  Require(state.seconds_since_load_end > 5067.0 && state.seconds_since_load_end < 5068.0, "time since the last load end");
  Require(state.pause_gap_seconds > 5057.0 && state.pause_gap_seconds < 5058.0, "a gap of minutes is a pause");
  Require(state.pause_gap_ended_seconds_before > 6.0 && state.pause_gap_ended_seconds_before < 7.0, "when the pause ended");

  const auto quiet = skydiag::dump_tool::internal::BuildBlackboxFreezeSummary(
    { Event(EventType::kPerfHitch, 10000.0, {}, 6488) }, false);
  Require(quiet.pause_gap_seconds == 0.0 && quiet.open_menus.empty() && quiet.seconds_since_load_end < 0.0,
    "a stutter is not a pause and no load means no load time");

  // Quiet play writes no events: 15 minutes after the load the newest event is
  // still the LoadEnd, so times are measured to the last heartbeat.
  const auto quietPlay = skydiag::dump_tool::internal::BuildBlackboxFreezeSummary(
    { Event(EventType::kLoadEnd, 1000.0) }, false, 901000.0);
  Require(quietPlay.seconds_since_load_end > 899.0 && quietPlay.seconds_since_load_end < 901.0,
    "time since the load is measured to the last heartbeat, not the newest event");
  const auto noHeartbeat = skydiag::dump_tool::internal::BuildBlackboxFreezeSummary(
    { Event(EventType::kLoadEnd, 1000.0), Event(EventType::kMenuOpen, 4000.0, "Console") }, false, 2000.0);
  Require(noHeartbeat.seconds_since_load_end > 2.9 && noHeartbeat.seconds_since_load_end < 3.1,
    "an older heartbeat does not pull the reference back");
}

// The ring keeps 65,536 events: a long session loses SessionStart, and
// plugins before v0.2.68 never wrote a Heartbeat event.
void TestMainThreadFromEvents()
{
  using skydiag::EventType;
  using skydiag::dump_tool::internal::InferMainThreadIdFromEvents;
  const auto at = [](skydiag::EventType type, double tMs, std::uint32_t tid, std::uint64_t b = 0) {
    auto row = Event(type, tMs);
    row.tid = tid;
    row.b = b;
    return row;
  };

  Require(!InferMainThreadIdFromEvents({ at(EventType::kThreadCreate, 1.0, 7) }).has_value(), "no main-thread event");
  // On 1.6.1170 menus, hitches and the heartbeat task run on job threads
  // (rc1 capture, 2026-10-18: tids 43864, 39912, 41636, 25652), so their tid
  // never names the main thread.
  Require(InferMainThreadIdFromEvents({ at(EventType::kSessionStart, 1.0, 100), at(EventType::kMenuOpen, 2.0, 200),
            at(EventType::kPerfHitch, 3.0, 201) }) == 100u,
    "SessionStart, not a menu or hitch thread");
  Require(InferMainThreadIdFromEvents({ at(EventType::kHeartbeat, 2.0, 43864, 100), at(EventType::kHeartbeat, 3.0, 25652, 100),
            at(EventType::kMenuClose, 4.0, 200) }) == 100u,
    "after SessionStart left the ring, the thread a Heartbeat names, not its own tid");
  Require(!InferMainThreadIdFromEvents({ at(EventType::kHeartbeat, 1.0, 25652, 0), at(EventType::kLoadEnd, 2.0, 200) }).has_value(),
    "an rc1 Heartbeat that names no thread is not evidence");
  Require(InferMainThreadIdFromEvents({ at(EventType::kSessionStart, 1.0, 100), at(EventType::kHeartbeat, 2.0, 25652, 0) }) == 100u,
    "and does not displace SessionStart");
}

AnalysisResult MakeHang()
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20260926_192448_760.dmp";
  r.freeze_analysis.has_analysis = true;
  r.freeze_analysis.state_id = "freeze_ambiguous";
  skydiag::dump_tool::SuspectItem suspect{};
  suspect.module_filename = L"CommunityShaders.dll";
  suspect.score = 1;
  suspect.confidence_level = i18n::ConfidenceLevel::kLow;
  r.suspects.push_back(suspect);
  r.suspects_from_stackwalk = true;
  r.suspects_from_main_thread = true;
  return r;
}

void TestEngineWaitWithConsoleOpen()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeHang();
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.wait_class = "sleep";
    r.main_thread_wait.wait_api = L"KERNELBASE.dll!SleepEx";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_wait.path_modules = { L"EngineFixes.dll", L"CommunityShaders.dll", L"hdtsmp64.dll" };
    r.blackbox_freeze_summary.open_menus = { L"Console" };
    BuildEvidenceAndSummary(r, lang);

    Require(Contains(r.summary_sentence, en ? L"waiting inside the game engine (SkyrimSE.exe" : L"게임 엔진(SkyrimSE.exe"),
      "the summary says the main thread waited in the engine");
    Require(Contains(r.summary_sentence, en ? L"Open at the time: Console." : L"당시 열려 있던 메뉴: Console."),
      "the summary names the open Console");
    Require(!Contains(r.summary_sentence, en ? L"actionable candidate" : L"실행 우선 후보"),
      "the summary does not name a stack module as the candidate");
    for (const auto& candidate : r.actionable_candidates) {
      Require(candidate.module_filename != L"CommunityShaders.dll", "a waiting main thread's stack makes no candidate");
    }
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next != std::wstring::npos && r.recommendations[next].rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0,
      "NextAction explains what the main thread was doing");
    Require(AnyStartsWith(r.recommendations, en ? L"[Context]" : L"[상황]", en ? L"Console" : L"콘솔"),
      "the open Console is pointed out");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Top suspect]" : L"[유력 후보]"),
      "no update/disable advice for a plugin that is only on the waiting main thread's stack");
    bool hasWaitEvidence = false;
    for (const auto& e : r.evidence) {
      hasWaitEvidence = hasWaitEvidence || Contains(e.title, en ? L"inside the game engine" : L"게임 엔진 안에서");
    }
    Require(hasWaitEvidence, "the wait is listed as evidence");
  }
}

void TestGraphicsDriverWaitAfterPause()
{
  auto r = MakeHang();
  r.main_thread_wait.kind = "graphics_driver_wait";
  r.main_thread_wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
  r.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
  r.graphics_env.enb_detected = true;
  r.graphics_env.injection_modules = { L"d3d11.dll", L"d3dcompiler_46e.dll" };
  r.blackbox_freeze_summary.pause_gap_seconds = 5057.6;
  r.blackbox_freeze_summary.pause_gap_ended_seconds_before = 7.0;
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);

  Require(Contains(r.summary_sentence, L"waiting inside the graphics driver (nvwgf2umx.dll"), "driver wait in the summary");
  Require(Contains(r.summary_sentence, L"A pause of 84 minutes"), "the pause before the freeze is in the summary");
  Require(AnyStartsWith(r.recommendations, L"[Main thread]", L"(detected: d3d11.dll, d3dcompiler_46e.dll)"), "driver advice names the injector DLLs found");
  Require(AnyStartsWith(r.recommendations, L"[Context]", L"pause of 84 minutes"), "the pause gets its own advice");
}

// The four field freezes on 1.6.1170: the engine polled a Direct3D query in
// a Sleep loop, so the report points at the GPU, not at the stack plugins.
void TestEngineGpuQueryPoll()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeHang();
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.engine_wait_detail = "gpu_query_poll";
    r.main_thread_wait.wait_class = "sleep";
    r.main_thread_wait.wait_api = L"KERNELBASE.dll!SleepEx";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_wait.path_modules = { L"EngineFixes.dll", L"CommunityShaders.dll" };
    r.graphics_env.reshade_detected = true;
    r.graphics_env.injection_modules = { L"dxgi.dll" };
    BuildEvidenceAndSummary(r, lang);

    Require(Contains(r.summary_sentence, en ? L"waiting for the GPU" : L"GPU를 기다리고"), "the summary says it waited for the GPU");
    Require(Contains(r.summary_sentence, L"ID3D11DeviceContext::GetData"), "the summary names the query poll");
    Require(!Contains(r.summary_sentence, en ? L"cannot tell what the engine was waiting for" : L"무엇을 기다렸는지는"),
      "a known poll does not say the wait is unknown");
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next != std::wstring::npos && r.recommendations[next].rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0 &&
              Contains(r.recommendations[next], en ? L"GPU driver" : L"GPU 드라이버") &&
              Contains(r.recommendations[next], L"dxgi.dll"),
      "NextAction gives the GPU-side advice");
    for (const auto& candidate : r.actionable_candidates) {
      Require(candidate.module_filename != L"CommunityShaders.dll", "the stack plugins make no candidate");
    }
  }
}

// The stack walk picked a WCT cycle thread, not the main thread: the main
// thread's wait says nothing about that thread's modules.
void TestOtherThreadSuspectsKeepTheirSignal()
{
  auto withMain = MakeHang();
  withMain.suspects[0].score = 12;
  withMain.suspects[0].confidence_level = i18n::ConfidenceLevel::kHigh;
  withMain.main_thread_wait.kind = "engine_wait";
  withMain.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  auto withCycleThread = withMain;
  withCycleThread.suspects_from_main_thread = false;
  BuildEvidenceAndSummary(withMain, i18n::Language::kEnglish);
  BuildEvidenceAndSummary(withCycleThread, i18n::Language::kEnglish);

  const auto hasStackSignal = [](const AnalysisResult& r) {
    for (const auto& candidate : r.actionable_candidates) {
      if (candidate.module_filename == L"CommunityShaders.dll") {
        return true;
      }
    }
    return false;
  };
  Require(!hasStackSignal(withMain), "the main thread's own stack makes no candidate");
  Require(hasStackSignal(withCycleThread), "a cycle thread's stack still makes a candidate");
}

// A module-level stall (the same module on the main thread and other stuck
// threads) or a deadlock explains the freeze; the wait advice must not
// contradict it as the first action.
void TestStallOutranksTheWaitAdvice()
{
  for (const auto& stateId : { std::string("synchronization_stall_likely"), std::string("deadlock_likely") }) {
    auto r = MakeHang();
    r.freeze_analysis.state_id = stateId;
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_wait.path_modules = { L"CommunityShaders.dll" };
    if (stateId == "synchronization_stall_likely") {
      r.hang_thread_module_consensus.has_consensus = true;
      r.hang_thread_module_consensus.module_filename = L"CommunityShaders.dll";
      r.hang_thread_module_consensus.matching_thread_count = 4u;
    }
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    Require(!AnyStartsWith(r.recommendations, L"[Main thread]"), "no wait advice when a stall explains the freeze");
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next == std::wstring::npos || r.recommendations[next].rfind(L"[Main thread]", 0) != 0,
      "NextAction is not the wait advice");
  }
}

// The thread group is found without looking at WCT. When WCT reported a wait
// cycle as well, the conclusion and the advice must not say that none was
// proven.
void TestThreadGroupDoesNotDenyAReportedWctCycle()
{
  for (const bool cycle : { false, true }) {
    auto r = MakeHang();
    r.freeze_analysis.state_id = cycle ? "deadlock_likely" : "synchronization_stall_likely";
    r.hang_thread_module_consensus.has_consensus = true;
    r.hang_thread_module_consensus.module_filename = L"CommunityShaders.dll";
    r.hang_thread_module_consensus.matching_thread_count = 4u;
    r.has_wct = true;
    r.wct_json_utf8 = std::string(R"({"threads":[{"tid":1,"isCycle":)") + (cycle ? "true" : "false") +
                      R"(}],"capture":{"kind":"hang","secondsSinceHeartbeat":40.0,"thresholdSec":10}})";
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    const bool denies = r.summary_sentence.find(L"WCT did not prove an OS lock cycle") != std::wstring::npos;
    const bool reports = r.summary_sentence.find(L"WCT also reported threads waiting in a cycle") != std::wstring::npos;
    Require(denies == !cycle && reports == cycle, "the conclusion follows what WCT reported");
    for (const auto& line : r.recommendations) {
      Require(!cycle || line.find(L"no OS lock cycle was proven") == std::wstring::npos,
        "no advice line denies the cycle either");
    }
  }
}

// The 2026-10-18 freeze without its Crash Logger log: both WCT passes show the
// main thread blocked in dxgi.dll on a critical section held by the DLSS
// frame-generation thread, which sat in the NVIDIA driver. The report leads
// with that thread; the main thread's stack plugins get no candidate advice.
AnalysisResult MakeLockOwnerWait(bool confirmed, std::wstring ownerTopModule)
{
  auto r = MakeHang();
  r.suspects[0].module_filename = L"HitchHunter.dll";
  r.suspects[0].inferred_mod_name = L"Hitch Hunter And Fixes";
  r.freeze_analysis.state_id = confirmed ? "lock_owner_wait" : "freeze_ambiguous";
  r.freeze_analysis.confidence_level = confirmed ? i18n::ConfidenceLevel::kMedium : i18n::ConfidenceLevel::kLow;
  r.main_thread_wait.kind = "graphics_driver_wait";
  r.main_thread_wait.wait_class = "sync";
  r.main_thread_wait.wait_api = L"ntdll.dll!RtlEnterCriticalSection";
  r.main_thread_wait.waiting_module = L"dxgi.dll";
  r.main_thread_wait.path_modules = { L"HitchHunter.dll", L"hdtsmp64.dll" };
  r.graphics_env.injection_modules = { L"dxgi.dll" };
  auto& owner = r.main_thread_lock_owner;
  owner.tid = 51944;
  owner.lock_type = "critical_section";
  owner.confirmed = confirmed;
  owner.thread_name = L"nv.sl.dlss_g.thread.dlssg";
  owner.top_module = std::move(ownerTopModule);
  return r;
}

// After the freeze of 2026-12-22 23:25: nvlddmkm 153 came just before the game's
// last response, and the engine then polled its Direct3D query for ever.
// secondsBefore is negative for an error after that response. The helper reads
// the driver log captureDelay seconds after the heartbeat's age and the name.
AnalysisResult MakeFreezeWithDriverError(double secondsBefore, std::uint64_t captureDelay = 5u)
{
  constexpr std::uint64_t kHeartbeatRead = 1797949554;
  constexpr double kSinceResponse = 31.6584749;
  const std::uint64_t until = kHeartbeatRead + captureDelay;
  auto r = MakeHang();
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261222_232554_199.dmp";
  r.main_thread_wait.kind = "engine_wait";
  r.main_thread_wait.engine_wait_detail = "gpu_query_poll";
  r.main_thread_wait.wait_api = L"KERNELBASE.dll!SleepEx";
  r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  r.has_wct = true;
  r.wct_json_utf8 = R"({"threads":[],"capture":{"kind":"hang","secondsSinceHeartbeat":31.6584749,"thresholdSec":30}})";
  r.dump_capture_unix = until + 2u;
  r.gpu_driver_log.recorded = true;
  r.gpu_driver_log.since_unix = kHeartbeatRead - 600u;
  r.gpu_driver_log.until_unix = until;
  r.gpu_driver_log.total = 1;
  r.gpu_driver_log.events = { { L"nvlddmkm", 153u, 2u,
    kHeartbeatRead - static_cast<std::uint64_t>(std::llround(kSinceResponse + secondsBefore)),
    L"Error occurred on GPUID: 100" } };
  return r;
}

void TestDriverErrorAroundAGpuFreeze()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto analyzed = [&](AnalysisResult r) {
      BuildEvidenceAndSummary(r, lang);
      return r;
    };
    const auto nextAction = [](const AnalysisResult& r) {
      const auto next = SelectNextActionIndex(r.recommendations);
      return next == std::wstring::npos ? std::wstring{} : r.recommendations[next];
    };
    const std::wstring_view mainTag = en ? L"[Main thread]" : L"[메인 스레드]";
    const std::wstring_view driverTag = en ? L"[GPU driver]" : L"[GPU 드라이버]";
    const std::wstring_view noRecovery = en
      ? L"if the driver error cost it the graphics device, it cannot recover on its own"
      : L"드라이버 오류로 그래픽 장치를 잃었다면 게임은 스스로 회복하지 못합니다";
    const std::wstring_view tenBefore = en ? L"(nvlddmkm 153) about 10 s before the game's last response"
                                           : L"게임의 마지막 응답 약 10초 전에 그래픽 드라이버 오류(nvlddmkm 153)";

    const auto before = analyzed(MakeFreezeWithDriverError(10.3));
    Require(before.quick_answer.case_id == "gpu_driver" && before.quick_answer.likelihood == "medium",
      "a driver error before a GPU freeze makes the driver side a medium lead");
    Require(Contains(before.quick_answer.why_not_certain, tenBefore) &&
              Contains(before.quick_answer.why_not_certain, en ? L"upscaler" : L"업스케일러"),
      "the quick answer says when the error came, and that a graphics mod can be behind it");
    Require(Contains(before.quick_answer.action, noRecovery) &&
              Contains(before.quick_answer.action, en ? L"undo any GPU overclock" : L"오버클럭"),
      "and that waiting does not help if the device is gone");
    Require(Contains(before.summary_sentence, tenBefore) &&
              Contains(before.summary_sentence, en ? L"(Confidence: Medium)" : L"(신뢰도: 중간)") &&
              !Contains(before.summary_sentence, en ? L"(Confidence: Low)" : L"(신뢰도: 낮음)"),
      "the summary sentence gives the same grade and time");
    const auto next = nextAction(before);
    Require(next.rfind(mainTag, 0) == 0 && Contains(next, tenBefore) && Contains(next, before.quick_answer.action),
      "the next action is the quick answer's");
    Require(!AnyStartsWith(before.recommendations, driverTag), "and no second line calls the same error unrelated");
    Require(std::any_of(before.evidence.begin(), before.evidence.end(),
              [&](const auto& item) { return Contains(item.details, tenBefore); }),
      "the evidence has the time");

    // A hung GPU stops the game before the driver reports it.
    const auto after = analyzed(MakeFreezeWithDriverError(-5.0));
    Require(after.quick_answer.likelihood == "medium" &&
              Contains(after.quick_answer.why_not_certain,
                en ? L"about 5 s after the game's last response" : L"게임의 마지막 응답 약 5초 뒤에"),
      "an error just after the last response counts too");
    const auto around = analyzed(MakeFreezeWithDriverError(0.3));
    Require(around.quick_answer.likelihood == "medium" &&
              Contains(around.quick_answer.why_not_certain,
                en ? L"around the game's last response" : L"게임의 마지막 응답 무렵에"),
      "whole-second clocks cannot order an error at the response");

    // A slow capture moves neither the time nor the limit.
    for (const std::uint64_t delay : { 0u, 44u }) {
      const auto slow = analyzed(MakeFreezeWithDriverError(10.3, delay));
      Require(slow.quick_answer.why_not_certain == before.quick_answer.why_not_certain &&
                slow.quick_answer.likelihood == "medium" &&
                analyzed(MakeFreezeWithDriverError(58.0, delay)).quick_answer.likelihood == "medium" &&
                analyzed(MakeFreezeWithDriverError(62.0, delay)).quick_answer.likelihood == "low",
        "the time counts from when the heartbeat was read, not from when the driver log was");
    }

    // Earlier in the session, no error, or no known response time: as before.
    auto noLog = MakeFreezeWithDriverError(10.3);
    noLog.gpu_driver_log = {};
    const auto baseline = analyzed(noLog);
    Require(baseline.quick_answer.likelihood == "low" && !Contains(baseline.quick_answer.action, noRecovery),
      "without a driver error the lead stays low");
    auto noAge = MakeFreezeWithDriverError(10.3);
    noAge.has_wct = false;
    noAge.wct_json_utf8.clear();
    auto renamed = MakeFreezeWithDriverError(10.3);
    renamed.dump_path = L"C:\\Logs\\freeze_Hang_copy.dmp";
    // The plugin starts the heartbeat's counter at its own start.
    auto neverResponded = MakeFreezeWithDriverError(10.3);
    neverResponded.has_blackbox = true;
    neverResponded.blackbox_heartbeat_not_started = true;
    for (const auto& r : { analyzed(MakeFreezeWithDriverError(62.0)), analyzed(noAge), analyzed(renamed),
           analyzed(neverResponded) }) {
      Require(r.quick_answer.likelihood == "low" && r.quick_answer.action == baseline.quick_answer.action &&
                r.quick_answer.why_not_certain == baseline.quick_answer.why_not_certain,
        "a far or untimed error does not change the quick answer");
      Require(AnyStartsWith(r.recommendations, driverTag), "it keeps the line of its own");
    }

    // Inside the driver: the same grade, but no claim about the engine's loop.
    for (const auto* kind : { "graphics_driver_wait", "graphics_driver_running" }) {
      auto inDriver = MakeFreezeWithDriverError(10.3);
      inDriver.main_thread_wait.kind = kind;
      inDriver.main_thread_wait.engine_wait_detail.clear();
      inDriver.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
      const auto r = analyzed(inDriver);
      Require(r.quick_answer.likelihood == "medium" && Contains(r.quick_answer.why_not_certain, tenBefore) &&
                Contains(r.summary_sentence, tenBefore) && Contains(nextAction(r), r.quick_answer.action),
        "a main thread inside the driver gets the same grade");
      Require(!Contains(r.quick_answer.action, noRecovery) && !Contains(r.summary_sentence, en ? L"never leaves" : L"빠져나오지"),
        "without saying that the engine cannot recover");
    }

    // The main thread waited on something else: the time is evidence only.
    auto elsewhere = MakeFreezeWithDriverError(10.3);
    elsewhere.main_thread_wait.engine_wait_detail.clear();
    auto elsewhereNoLog = elsewhere;
    elsewhereNoLog.gpu_driver_log = {};
    const auto other = analyzed(elsewhere);
    const auto otherBase = analyzed(elsewhereNoLog);
    Require(other.quick_answer.headline == otherBase.quick_answer.headline &&
              other.quick_answer.likelihood == otherBase.quick_answer.likelihood &&
              other.quick_answer.action == otherBase.quick_answer.action && other.summary_sentence == otherBase.summary_sentence,
      "a freeze outside the GPU keeps its answer");
    Require(AnyStartsWith(other.recommendations, driverTag) &&
              std::any_of(other.evidence.begin(), other.evidence.end(),
                [&](const auto& item) { return Contains(item.details, tenBefore); }),
      "with the driver line and the time as evidence");

    // A lock held by a thread in the driver is medium already: the error adds
    // its time and the advice.
    auto owned = MakeLockOwnerWait(/*confirmed=*/true, L"nvwgf2umx.dll");
    const auto source = MakeFreezeWithDriverError(10.3);
    owned.has_wct = true;
    owned.wct_json_utf8 = source.wct_json_utf8;
    owned.gpu_driver_log = source.gpu_driver_log;
    owned.dump_path = source.dump_path;
    const auto owner = analyzed(owned);
    Require(owner.quick_answer.case_id == "gpu_driver" && owner.quick_answer.likelihood == "medium" &&
              Contains(owner.summary_sentence, tenBefore) && Contains(nextAction(owner), tenBefore) &&
              Contains(nextAction(owner), owner.quick_answer.action) && !Contains(owner.quick_answer.action, noRecovery),
      "a lock owner in the driver gets the time and the same advice");
  }
}

void TestLockOwnerWaitLeadsTheReport()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeLockOwnerWait(/*confirmed=*/true, L"nvwgf2umx.dll");
    BuildEvidenceAndSummary(r, lang);

    Require(Contains(r.summary_sentence, en ? L"held by thread 51944 (nv.sl.dlss_g.thread.dlssg" : L"스레드 51944(nv.sl.dlss_g.thread.dlssg"),
      "the summary names the lock owner");
    Require(Contains(r.summary_sentence, en ? L"inside the graphics driver (nvwgf2umx.dll)" : L"그래픽 드라이버(nvwgf2umx.dll) 안에"),
      "an owner in the GPU driver is said so");
    Require(Contains(r.summary_sentence, en ? L"Confidence: Medium" : L"신뢰도: 중간"), "a confirmed owner is medium");
    Require(!Contains(r.summary_sentence, en ? L"waiting inside the graphics driver (dxgi.dll" : L"그래픽 드라이버(dxgi.dll"),
      "the main thread's own wait module is not blamed");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Top suspect]" : L"[유력 후보]"), "no stack-candidate advice");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Actionable candidate]" : L"[행동 우선 후보]"), "no candidate advice");
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next != std::wstring::npos && r.recommendations[next].rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0 &&
              Contains(r.recommendations[next], en ? L"held by thread 51944" : L"스레드 51944") &&
              Contains(r.recommendations[next], L"(nvwgf2umx.dll)") &&
              Contains(r.recommendations[next], en ? L"GPU driver" : L"GPU 드라이버"),
      "NextAction is the lock owner in the GPU driver");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Main thread] The main thread was waiting in the graphics driver" : L"[메인 스레드] 메인 스레드가 그래픽 드라이버"),
      "no advice blaming the main thread's driver wait");
    Require(!AnyStartsWith(r.recommendations, en ? L"[Hang] No WCT cycle" : L"[프리징] WCT cycle이 없으면"), "a lock wait is no busy wait");
  }

  // An owner outside the graphics stack: no GPU advice, look at that thread.
  auto plugin = MakeLockOwnerWait(/*confirmed=*/true, L"SomePlugin.dll");
  BuildEvidenceAndSummary(plugin, i18n::Language::kEnglish);
  Require(!Contains(plugin.summary_sentence, L"GPU"), "no GPU hint for a plugin owner");
  Require(AnyStartsWith(plugin.recommendations, L"[Main thread]", L"Look at what that thread runs"), "owner advice");
  Require(!AnyStartsWith(plugin.recommendations, L"[Main thread]", L"GPU driver"), "no GPU advice");
  Require(!AnyStartsWith(plugin.recommendations, L"[Top suspect]"), "no stack-candidate advice");

  // One WCT pass only: as before, a low-confidence pointer at the owner, and
  // the stack candidates keep their advice.
  auto unconfirmed = MakeLockOwnerWait(/*confirmed=*/false, L"nvwgf2umx.dll");
  BuildEvidenceAndSummary(unconfirmed, i18n::Language::kEnglish);
  Require(Contains(unconfirmed.summary_sentence, L"Only one WCT pass named this owner"), "unconfirmed owner said so");
  Require(Contains(unconfirmed.summary_sentence, L"Confidence: Low"), "unconfirmed owner is low");
  Require(!Contains(unconfirmed.summary_sentence, L"GPU"), "no GPU hint for an unconfirmed owner");
  Require(AnyStartsWith(unconfirmed.recommendations, L"[Top suspect]"), "unconfirmed owner keeps the stack-candidate advice");
}

// A WCT cycle or a loader stall is what the recommendations lead with; the
// summary must not say instead that the engine wait cannot be explained.
void TestStallOutranksTheWaitSummary()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    for (const auto& stateId : { std::string("deadlock_likely"), std::string("loader_stall_likely") }) {
      auto r = MakeHang();
      r.freeze_analysis.state_id = stateId;
      r.freeze_analysis.confidence_level = i18n::ConfidenceLevel::kHigh;
      r.main_thread_wait.kind = "engine_wait";
      r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
      r.main_thread_wait.path_modules = { L"CommunityShaders.dll" };
      BuildEvidenceAndSummary(r, lang);
      const bool deadlock = stateId == "deadlock_likely";
      Require(Contains(r.summary_sentence,
                deadlock ? (en ? L"a deadlock is the main interpretation" : L"데드락이 가장 유력한 해석")
                         : (en ? L"a loader stall" : L"로딩 정지")),
        "the summary leads with the stall");
      Require(!Contains(r.summary_sentence, en ? L"cannot tell what the engine was waiting for" : L"무엇을 기다렸는지는"),
        "not the unexplained engine wait");
      Require(Contains(r.summary_sentence, en ? L"(Confidence: High)" : L"(신뢰도: 높음)"), "the freeze confidence");
      Require(!Contains(r.summary_sentence, L"CommunityShaders.dll"), "the waiting main thread's stack is not named");
    }
  }

  // The stack came from a thread of the cycle, not from the waiting main thread.
  auto cycle = MakeHang();
  cycle.freeze_analysis.state_id = "deadlock_likely";
  cycle.freeze_analysis.confidence_level = i18n::ConfidenceLevel::kMedium;
  cycle.main_thread_wait.kind = "engine_wait";
  cycle.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  cycle.suspects_from_main_thread = false;
  BuildEvidenceAndSummary(cycle, i18n::Language::kEnglish);
  Require(Contains(cycle.summary_sentence, L"The stack of a waiting thread points to CommunityShaders.dll"),
    "a cycle thread's module is named");

  // No stall state, but the suspect is from another thread: it is named, as
  // its candidate is.
  auto other = MakeHang();
  other.main_thread_wait.kind = "engine_wait";
  other.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  other.suspects_from_main_thread = false;
  BuildEvidenceAndSummary(other, i18n::Language::kEnglish);
  Require(Contains(other.summary_sentence, L"CommunityShaders.dll"), "the other thread's suspect is in the summary");
  Require(!Contains(other.summary_sentence, L"cannot tell what the engine was waiting for"), "not the bystander sentence");
}

// The report keeps an overview and the most recent events; the full ring
// buffer is in the blackbox companion file.
void TestReportKeepsRecentEvents()
{
  AnalysisResult r = MakeHang();
  r.has_blackbox = true;
  for (std::uint32_t i = 0; i < 200; ++i) {
    auto row = Event(i % 2 == 0 ? skydiag::EventType::kMenuOpen : skydiag::EventType::kMenuClose, 5061700.0 + i);
    row.i = i;
    row.type_name = i % 2 == 0 ? L"MenuOpen" : L"MenuClose";
    r.events.push_back(row);
  }
  // A resource loaded late in a long session (over 1,000,000 ms).
  skydiag::dump_tool::ResourceRow resource{};
  resource.t_ms = 2915650.0;
  resource.tid = 10376;
  resource.kind = L"nif";
  resource.path = L"meshes\\clutter\\example.nif";
  r.resources.push_back(resource);
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
  const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
  Require(report.find("Events: 200 over 0.2 s (MenuOpen 100, MenuClose 100)") != std::string::npos, "event overview");
  Require(report.find("(last 60 of 200; all of them are in *_SkyrimDiagBlackbox.jsonl)") != std::string::npos,
    "the report says where the rest is");
  Require(report.find("[139] ") == std::string::npos && report.find("[140] ") != std::string::npos &&
            report.find("[199] ") != std::string::npos,
    "only the last 60 events are listed");
  Require(report.find("t_ms=5061899.0 ") != std::string::npos && report.find("e+06") == std::string::npos,
    "times are never in scientific notation");
  Require(report.find("- t_ms=2915650 tid=10376 [nif] meshes\\clutter\\example.nif") != std::string::npos,
    "resource times are whole milliseconds, and the path follows");
}

// Captures of the same freeze land in one bucket even when the stack below
// the wait differs, and a different wait is a different bucket.
void TestFreezesGroupByTheMainThreadWait()
{
  const auto gpuPoll = [](std::uint64_t deepFrameOffset) {
    auto r = MakeHang();
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.engine_wait_detail = "gpu_query_poll";
    r.main_thread_wait.wait_api = L"KERNELBASE.dll!SleepEx";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.stackwalk_primary_frames = { L"frame" };
    r.stackwalk_primary_bucket_frames = { { L"SkyrimSE.exe", 0xE46E21 }, { L"CommunityShaders.dll", deepFrameOffset } };
    skydiag::dump_tool::internal::ComputeCrashBucket(r);
    return r.crash_bucket_key;
  };
  const auto first = gpuPoll(0x1000);
  Require(first.rfind(L"HANG1-", 0) == 0, "a freeze with a classified wait gets a wait bucket");
  Require(gpuPoll(0x2000) == first, "the stack below the wait does not split the bucket");

  auto driver = MakeHang();
  driver.main_thread_wait.kind = "graphics_driver_wait";
  driver.main_thread_wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
  driver.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
  skydiag::dump_tool::internal::ComputeCrashBucket(driver);
  Require(driver.crash_bucket_key.rfind(L"HANG1-", 0) == 0 && driver.crash_bucket_key != first,
    "a different wait is a different bucket");

  auto running = MakeHang();
  running.main_thread_wait.kind = "running";
  running.stackwalk_primary_frames = { L"frame" };
  running.stackwalk_primary_bucket_frames = { { L"SomePlugin.dll", 0x10 } };
  skydiag::dump_tool::internal::ComputeCrashBucket(running);
  Require(running.crash_bucket_key.rfind(L"CTD3-", 0) == 0, "a running main thread keeps the stack bucket");

  AnalysisResult crash{};
  crash.exc_code = 0xC0000005u;
  crash.fault_module_filename = L"SmoothCam.dll";
  crash.fault_module_offset = 0x15FCC;
  skydiag::dump_tool::internal::ComputeCrashBucket(crash);
  Require(crash.crash_bucket_key.rfind(L"CTD3-", 0) == 0, "crashes keep the stack bucket");
}

// A lock-owner freeze is bucketed by the owner thread, not by the driver wait
// the main thread shares with every ordinary driver freeze.
void TestLockOwnerFreezesGroupByTheOwner()
{
  const auto lockOwnerFreeze = [](const char* state, std::uint32_t tid, const wchar_t* topModule) {
    auto r = MakeHang();
    r.main_thread_wait.kind = "graphics_driver_wait";
    r.main_thread_wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
    r.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
    r.main_thread_lock_owner.tid = tid;
    r.main_thread_lock_owner.confirmed = true;
    r.main_thread_lock_owner.thread_name = L"nv.sl.dlss_g.present";
    r.main_thread_lock_owner.top_module = topModule;
    r.main_thread_lock_owner.top_frames = { std::wstring(topModule) + L"+0x" + std::to_wstring(tid) };
    skydiag::dump_tool::internal::ComputeCrashBucket(r);
    const auto waitKey = r.crash_bucket_key;
    r.freeze_analysis.state_id = state;
    const bool rekeyed = skydiag::dump_tool::internal::RekeyLockOwnerFreezeBucket(r);
    Require(rekeyed && r.crash_bucket_key != waitKey, "the owner replaces the main thread's wait in the key");
    Require(!skydiag::dump_tool::internal::RekeyLockOwnerFreezeBucket(r), "rekeying twice changes nothing");
    auto direct = r;
    skydiag::dump_tool::internal::ComputeCrashBucket(direct);
    Require(direct.crash_bucket_key == r.crash_bucket_key, "the same key whichever way it is computed");
    return r.crash_bucket_key;
  };
  const auto first = lockOwnerFreeze("lock_owner_wait", 4012, L"nvwgf2umx.dll");
  Require(first.rfind(L"HANG1-", 0) == 0, "a freeze bucket");
  Require(lockOwnerFreeze("lock_owner_wait", 9120, L"nvwgf2umx.dll") == first, "the owner's tid does not split it");
  Require(lockOwnerFreeze("lock_owner_wait", 4012, L"SomePlugin.dll") != first, "a different owner module does");
  const auto deadlock = lockOwnerFreeze("crash_logger_thread_dump_deadlock", 4012, L"nvwgf2umx.dll");
  Require(deadlock != first, "the Crash Logger deadlock has its own bucket");
  Require(lockOwnerFreeze("crash_logger_thread_dump_deadlock", 7700, L"SomePlugin.dll") == deadlock,
    "whichever thread the dump suspended");

  // A lock-owner wait with nothing naming the owner keeps the wait key.
  auto unnamed = MakeHang();
  unnamed.main_thread_wait.kind = "graphics_driver_wait";
  unnamed.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
  skydiag::dump_tool::internal::ComputeCrashBucket(unnamed);
  const auto unnamedWaitKey = unnamed.crash_bucket_key;
  unnamed.main_thread_lock_owner.tid = 4012;
  unnamed.freeze_analysis.state_id = "lock_owner_wait";
  Require(!skydiag::dump_tool::internal::RekeyLockOwnerFreezeBucket(unnamed) && unnamed.crash_bucket_key == unnamedWaitKey,
    "an owner with no module and no name does not split the wait bucket");

  // Any other state keeps the wait key, even with a lock owner named.
  auto ordinary = MakeHang();
  ordinary.main_thread_wait.kind = "graphics_driver_wait";
  ordinary.main_thread_wait.wait_api = L"KERNELBASE.dll!WaitForSingleObjectEx";
  ordinary.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
  skydiag::dump_tool::internal::ComputeCrashBucket(ordinary);
  const auto ordinaryKey = ordinary.crash_bucket_key;
  ordinary.main_thread_lock_owner.tid = 4012;
  ordinary.main_thread_lock_owner.top_module = L"nvwgf2umx.dll";
  for (const char* state : { "freeze_ambiguous", "deadlock_likely", "loader_stall_likely" }) {
    ordinary.freeze_analysis.state_id = state;
    Require(!skydiag::dump_tool::internal::RekeyLockOwnerFreezeBucket(ordinary) &&
              ordinary.crash_bucket_key == ordinaryKey,
      "other freeze states keep the main thread's wait key");
  }
}

void TestFreezeEpisodes()
{
  namespace fs = std::filesystem;
  using namespace skydiag::dump_tool;
  const fs::path dir = fs::temp_directory_path() / "skydiag_freeze_episode_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const auto add = [&](char digest, std::uint64_t t, const char* heartbeat, std::uint64_t site = 42,
                       bool manual = false, std::string kind = "freeze") {
    auto r = MakeHang();
    r.language = i18n::Language::kEnglish;
    r.is_hang_like = true;
    r.is_manual_capture = manual;
    r.dump_identity = { std::string(64, digest), 100, t };
    r.dump_capture_unix = t;
    r.quick_answer.kind = kind;
    r.quick_answer.headline = L"Suspected mod: X (X.dll)";
    r.quick_answer.likelihood_text = L"possible";
    r.main_thread_wait.kind = "engine_wait";
    r.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    r.main_thread_wait.wait_site_rva = site;
    r.freeze_episode_key = heartbeat;
    internal::ComputeCrashBucket(r);
    AppendCrashHistoryEntry(dir / "crash_history.json", r.dump_path, "2026-12-19T00:00:00Z", r);
    return r;
  };
  add('a', 100, "later");
  add('b', 10, "first");
  add('c', 12, "first");
  Require(add('d', 13, "elsewhere", 41).freeze_recurrence.occurrences == 1, "different wait location");
  Require(add('e', 14, "manual", 42, true).freeze_recurrence.key.empty(), "manual capture excluded");
  Require(add('f', 15, "loading", 42, false, "loading").freeze_recurrence.occurrences == 1, "loading separate");
  const auto r = add('1', 20, "now");
  Require(r.freeze_recurrence.occurrences == 2 && r.freeze_recurrence.previous_capture_unix == 10 &&
    r.freeze_recurrence.first_capture_unix == 10 && Contains(r.quick_answer.context_note, L"causes may differ"),
    "two dumps from one earlier stopped heartbeat count once, future excluded");
  const auto lines = QuickAnswerReportLines(r.quick_answer, true);
  Require(QuickAnswerHeadlineLine(r.quick_answer) == L"Suspected mod: X (X.dll) — possible" &&
    lines.size() >= 3 && lines[2] == L"  " + r.quick_answer.context_note, "likelihood stays with the suspect");
  const auto summary = BuildSummaryJson(r, dir, L"stem", false);
  Require(summary.at("freeze_analysis").at("recurrence").at("occurrences") == 2, "episode count in JSON");
  Require(summary["freeze_analysis"]["recurrence"]["capture_unix"] == 20 &&
          summary["freeze_analysis"]["recurrence"]["history_fingerprint"] == r.freeze_recurrence.history_fingerprint,
          "viewer receives the history used by the counter");
  Require(add('1', 21, "now").freeze_recurrence.occurrences == 2, "copied dump with a new timestamp");
  Require(add('2', 22, "unknown", 0).freeze_recurrence.key.empty(), "weak waits have no group");
  const auto file = dir / "crash_history.json";
  const auto originalPermissions = fs::status(file).permissions();
  fs::permissions(file, fs::perms::owner_read, fs::perm_options::replace);
  const auto blocked = add('a', 100, "later");
  fs::permissions(file, originalPermissions, fs::perm_options::replace);
  const auto pending = BuildSummaryJson(blocked, dir, L"stem", false).at("freeze_analysis");
  Require(pending.at("history_pending") == true && pending.at("recurrence").is_null(),
          "no saved fingerprint when history could not be written");
  const auto recovered = add('a', 100, "later");
  Require(!recovered.freeze_history_pending && recovered.freeze_recurrence.occurrences == 3,
          "history recovers after write access returns");
  const auto dialog = [&](char digest, std::uint64_t time, const wchar_t* title, const wchar_t* body,
                          const wchar_t* named = L"") {
    auto item = MakeHang();
    item.is_hang_like = true;
    item.dump_identity = { std::string(64, digest), 100, time };
    item.dump_capture_unix = time;
    item.quick_answer.kind = "freeze";
    item.freeze_analysis.state_id = "modal_dialog_wait";
    item.modal_dialog_wait.detected = true;
    item.modal_dialog_wait.dialog_title = title;
    item.modal_dialog_wait.dialog_text = body;
    item.modal_dialog_wait.named_module_filename = named;
    internal::ComputeCrashBucket(item);
    AppendCrashHistoryEntry(dir / "crash_history.json", item.dump_path, "2026-12-19T00:00:00Z", item);
    return item.freeze_recurrence.occurrences;
  };
  Require(dialog('3', 30, L"A.dll", L"") == 1 && dialog('4', 31, L"B.dll", L"") == 1 &&
          dialog('5', 32, L" b.DLL ", L"") == 2, "distinguish dialog titles even without a caller");
  Require(dialog('6', 33, L"Error", L"version", L"A.dll") == 1 &&
          dialog('7', 34, L"Error", L"version", L"B.dll") == 1 &&
          dialog('8', 35, L"Error", L"file", L"B.dll") == 1 &&
          dialog('9', 36, L"", L"") == 0, "dialog body and named DLL distinguish generic error windows");
  CrashHistory linked;
  auto row = [](const char* id, const char* root, const char* episode, std::uint64_t time) {
    CrashHistoryEntry e{};
    e.dump_file = std::string(id) + ".dmp";
    e.dump_identity_key = id;
    e.root_incident_id = root;
    e.freeze_episode_key = episode;
    e.freeze_group_key = "FRZ1-group";
    e.capture_unix = time;
    return e;
  };
  linked.AddEntry(row("a", "incident-A", "one", 10));
  linked.AddEntry(row("b", "incident-A", "two", 11));
  linked.AddEntry(row("c", "", "two", 12));
  linked.AddEntry(row("d", "", "later", 40));
  const auto related = linked.GetFreezeRecurrence(row("e", "incident-B", "three", 30));
  Require(related.occurrences == 2 && related.previous_capture_unix == 10,
    "a shared incident and a shared heartbeat can link a set of copies");
  Require(linked.GetFreezeRecurrence(row("f", "incident-A", "extra", 30)).occurrences == 1,
    "the current incident excludes all connected observations");
  CrashHistory noBeat;
  noBeat.AddEntry(row("a", "hang_1", "", 10));
  noBeat.AddEntry(row("b", "hang_1", "", 12));
  const auto duplicated = noBeat.GetFreezeRecurrence(row("b", "", "", 12));
  Require(duplicated.occurrences == 1 && duplicated.first_capture_unix == 10,
          "a copy without a manifest retains its binding when the heartbeat was missing");
  Require(noBeat.GetFreezeRecurrence(row("c", "hang_2", "", 20)).occurrences == 2,
          "two earlier captures bound to one hang count only once");
  CrashHistory fingerprint;
  fingerprint.AddEntry(row("a", "hang_1", "hb", 10));
  fingerprint.AddEntry(row("b", "hang_2", "hb2", 20));
  fingerprint.AddEntry(row("c", "hang_3", "hb3", 30));
  Require(fingerprint.GetFreezeRecurrence(row("b", "hang_2", "hb2", 20)).history_fingerprint == "197e2e0ce642f1ac",
          "fingerprint agrees with the viewer and ignores future captures");
  fs::remove_all(dir, ec);
}

// AnalyzeDump reads the history again once a lock-owner state rekeys the
// bucket: what it holds must then be the new bucket's alone, not both.
void TestHistoryFollowsTheRekeyedBucket()
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "skydiag_rekey_history_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const fs::path historyPath = dir / "crash_history.json";

  auto r = MakeHang();
  r.main_thread_wait.kind = "graphics_driver_wait";
  r.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
  r.main_thread_lock_owner.tid = 4012;
  r.main_thread_lock_owner.confirmed = true;
  r.main_thread_lock_owner.top_module = L"SomePlugin.dll";
  r.freeze_analysis.state_id.clear();
  skydiag::dump_tool::internal::ComputeCrashBucket(r);
  const auto waitKey = skydiag::dump_tool::WideToUtf8(r.crash_bucket_key);
  auto rekeyed = r;
  rekeyed.freeze_analysis.state_id = "lock_owner_wait";
  Require(skydiag::dump_tool::internal::RekeyLockOwnerFreezeBucket(rekeyed), "the state rekeys the bucket");
  const auto ownerKey = skydiag::dump_tool::WideToUtf8(rekeyed.crash_bucket_key);

  skydiag::dump_tool::CrashHistory history;
  for (int i = 0; i < 3; ++i) {
    skydiag::dump_tool::CrashHistoryEntry entry{};
    entry.timestamp_utc = "2026-10-1" + std::to_string(i) + "T00:00:00Z";
    entry.dump_file = "wait_" + std::to_string(i) + ".dmp";
    entry.bucket_key = waitKey;
    entry.candidate_keys = { "communityshaders" };
    history.AddEntry(entry);
  }
  skydiag::dump_tool::CrashHistoryEntry ownerEntry{};
  ownerEntry.timestamp_utc = "2026-10-15T00:00:00Z";
  ownerEntry.dump_file = "owner.dmp";
  ownerEntry.bucket_key = ownerKey;
  ownerEntry.candidate_keys = { "someplugin" };
  history.AddEntry(ownerEntry);
  Require(history.SaveToFile(historyPath), "history saved");

  const std::wstring dumpPath = (dir / L"SkyrimDiag_Hang_20261018_190444_914.dmp").wstring();
  skydiag::dump_tool::LoadCrashHistoryContext(historyPath, dumpPath, "2026-10-22T00:00:00Z", r);
  Require(r.history_correlation.count == 4u, "the wait bucket's three earlier freezes");
  Require(r.bucket_candidate_repeats.size() == 1u && r.bucket_candidate_repeats[0].candidate_key == "communityshaders",
    "the wait bucket's candidate");

  r.freeze_analysis.state_id = "lock_owner_wait";
  Require(skydiag::dump_tool::internal::RekeyLockOwnerFreezeBucket(r), "rekeyed after freeze analysis");
  skydiag::dump_tool::LoadCrashHistoryContext(historyPath, dumpPath, "2026-10-22T00:00:00Z", r);
  Require(r.history_correlation.count == 2u && r.history_correlation.first_seen == "2026-10-15T00:00:00Z",
    "only the owner bucket's earlier freeze");
  Require(r.bucket_candidate_repeats.size() == 1u && r.bucket_candidate_repeats[0].candidate_key == "someplugin",
    "the wait bucket's candidates are gone, not added to");

  fs::remove_all(dir, ec);
}

// A history this analyzer cannot read is never saved over: every earlier
// entry would be replaced by the new one. A damaged one is set aside as it
// was and a new one starts; one of a version it does not know stays as is.
// A field of another type in one entry costs that field, not the history.
void TestHistoryThatDoesNotLoadIsKept()
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "skydiag_unreadable_history_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const fs::path historyPath = dir / "crash_history.json";
  const auto write = [](const fs::path& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
  };
  const auto read = [](const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  };
  const auto append = [&](const wchar_t* dumpName, const char* timestamp) {
    AnalysisResult r{};
    skydiag::dump_tool::AppendCrashHistoryEntry(historyPath, (dir / dumpName).wstring(), timestamp, r);
    return r;
  };

  const std::string damaged = "{ \"version\": 3, \"entries\": [ {";
  write(historyPath, damaged);
  fs::last_write_time(historyPath, fs::file_time_type::clock::now() - std::chrono::hours(72));
  auto r = append(L"SkyrimDiag_Crash_20261031_120000_000.dmp", "2026-10-31T12:00:00Z");
  const fs::path aside = dir / "crash_history.json.corrupt.20261031T120000Z";
  Require(fs::exists(aside) && read(aside) == damaged, "a damaged history is set aside as it was");
  Require(fs::file_time_type::clock::now() - fs::last_write_time(aside) < std::chrono::hours(1),
    "the copy is dated now, so retention keeps it for a day");
  Require(AnyStartsWith(r.diagnostics, L"[History]", L"crash_history.json.corrupt."), "the analysis names the copy");
  skydiag::dump_tool::CrashHistory history;
  Require(history.LoadFromFile(historyPath) && history.Size() == 1u, "a new history starts with this crash");

  const std::string unknownVersion = "{\"version\": 9, \"entries\": []}";
  write(historyPath, unknownVersion);
  r = append(L"SkyrimDiag_Crash_20261031_120001_000.dmp", "2026-10-31T12:00:01Z");
  Require(read(historyPath) == unknownVersion, "a history of an unknown version is not saved over");
  Require(AnyStartsWith(r.diagnostics, L"[History]", L"version"), "the analysis says it was left as is");

  write(historyPath,
    R"({"version":3,"entries":[{"timestamp_utc":"2026-10-01T00:00:00Z","dump_file":"old.dmp","bucket_key":7,)"
    R"("top_suspect":["x"],"candidate_keys":["a"]}]})");
  append(L"SkyrimDiag_Crash_20261031_120002_000.dmp", "2026-10-31T12:00:02Z");
  Require(history.LoadFromFile(historyPath) && history.Size() == 2u, "an entry with a field of another type stays");

  fs::remove_all(dir, ec);
}

// A step that fails part way leaves the result as it was before it, keeping
// its diagnostics and a line naming it; a step that works keeps its result.
void TestFailedOptionalStepLeavesNoHalfResult()
{
  AnalysisResult r{};
  r.crash_logger_version = L"v1-27-0-0";
  skydiag::dump_tool::RunOptionalStep(L"Crash Logger log", r, [&] {
    r.crash_logger_log_path = L"C:\\SKSE\\crash-2026-10-31-12-00-00.log";
    r.crash_logger_version = L"half read";
    r.diagnostics.push_back(L"[CrashLogger] paired");
    throw std::runtime_error("bad frame");
  });
  Require(r.crash_logger_log_path.empty() && r.crash_logger_version == L"v1-27-0-0",
    "a failed step leaves no half result");
  Require(r.diagnostics.size() == 2u && r.diagnostics[0] == L"[CrashLogger] paired" &&
            r.diagnostics[1] == L"[Optional input] Crash Logger log skipped: bad frame",
    "its own diagnostics stay, and a line names it");
  skydiag::dump_tool::RunOptionalStep(L"plugin scan", r, [&] { r.has_plugin_scan = true; });
  Require(r.has_plugin_scan && r.diagnostics.size() == 2u, "a step that works keeps its result");
}

// Under a lock-owner state the main thread's stack names no candidate, so the
// JSON, the report and the viewer's headline cannot lead with a bystander.
void TestLockOwnerStatesHaveNoStackCandidates()
{
  for (const char* state : { "lock_owner_wait", "crash_logger_thread_dump_deadlock" }) {
    auto r = MakeHang();
    r.main_thread_wait.kind = "running";
    r.suspects[0].confidence_level = i18n::ConfidenceLevel::kHigh;
    r.main_thread_lock_owner.tid = 4012;
    r.main_thread_lock_owner.confirmed = true;
    r.freeze_analysis.state_id = state;
    BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
    Require(r.actionable_candidates.empty(), "no stack-derived actionable candidate under a lock-owner state");

    auto running = MakeHang();
    running.main_thread_wait.kind = "running";
    running.suspects[0].confidence_level = i18n::ConfidenceLevel::kHigh;
    BuildEvidenceAndSummary(running, i18n::Language::kEnglish);
    Require(!running.actionable_candidates.empty(), "the same stack still names a candidate otherwise");
  }
}

// Plugins on a waiting main thread's stack are bystanders; recording them as
// the bucket's candidates would let every repeat of the freeze vote for them.
void TestBystanderStackIsNotRecordedInHistory()
{
  auto wait = MakeHang();
  wait.main_thread_wait.kind = "engine_wait";
  wait.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  Require(skydiag::dump_tool::CollectHistoryCandidateKeys(wait).empty(), "bystander suspects are not history candidates");

  auto running = MakeHang();
  running.main_thread_wait.kind = "running";
  const auto keys = skydiag::dump_tool::CollectHistoryCandidateKeys(running);
  Require(!keys.empty(), "a running main thread still records its stack suspects");

  auto lockOwner = running;
  lockOwner.freeze_analysis.state_id = "lock_owner_wait";
  lockOwner.main_thread_lock_owner.tid = 4012;
  skydiag::dump_tool::ActionableCandidate candidate{};
  candidate.display_name = L"CommunityShaders";
  candidate.module_filename = L"CommunityShaders.dll";
  lockOwner.actionable_candidates.push_back(candidate);
  Require(skydiag::dump_tool::CollectHistoryCandidateKeys(lockOwner).empty(),
    "a lock-owner wait does not record the main thread's bystanders in the owner's bucket");
}

// The summary keeps plugin counts, not the ~1 MB per-plugin list that the
// analysis reads from the dump itself.
void TestSummaryKeepsPluginCountsOnly()
{
  AnalysisResult r = MakeHang();
  r.has_plugin_scan = true;
  r.plugin_scan_json_utf8 = R"({"game_exe_version":"1.6.1170.0","plugins_source":"mo2_profile","plugins":[
    {"filename":"Skyrim.esm","is_active":true,"is_esl":false,"masters":[]},
    {"filename":"A.esl","is_active":true,"is_esl":true,"masters":["Skyrim.esm"]},
    {"filename":"B.esp","is_active":false,"is_esl":false,"masters":["Skyrim.esm"]}],
    "skse_log":{"status":"matched"}})";
  const auto summary = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
  const auto& scan = summary["plugin_scan"];
  Require(!scan.contains("plugins"), "the per-plugin list is left out");
  Require(scan["plugin_count"] == 3 && scan["active_plugin_count"] == 2 && scan["light_plugin_count"] == 1, "counts");
  Require(scan["game_exe_version"] == "1.6.1170.0" && scan["skse_log"]["status"] == "matched", "other fields stay");

  r.plugin_scan_json_utf8 = std::string(10000, '{');
  const auto broken = skydiag::dump_tool::BuildSummaryJson(r, std::filesystem::temp_directory_path(), L"stem", false);
  Require(broken["plugin_scan"].is_null() && broken["plugin_scan_raw"].get<std::string>().size() == 4096u,
    "an unparsable scan keeps only a preview");
}

// Advice that does not fit the capture is left out: stutter advice in a crash
// report, "fault module not found" for a freeze, freeze-state advice for a
// manual capture of a running game, and load-order upkeep next to a dialog
// that already explains the freeze.
void TestAdviceFitsTheCapture()
{
  const auto hitch = [] {
    auto row = Event(skydiag::EventType::kPerfHitch, 1000.0, {}, 600);
    row.type_name = L"PerfHitch";
    return row;
  };

  AnalysisResult crash{};
  crash.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261007_123742_440.dmp";
  crash.exc_code = 0xC0000005u;
  crash.has_blackbox = true;
  crash.events = { hitch() };
  BuildEvidenceAndSummary(crash, i18n::Language::kEnglish);
  Require(!AnyStartsWith(crash.recommendations, L"[Performance]"), "no stutter advice in a crash report");

  auto hang = MakeHang();
  hang.has_blackbox = true;
  hang.events = { hitch() };
  BuildEvidenceAndSummary(hang, i18n::Language::kEnglish);
  Require(!AnyStartsWith(hang.recommendations, L"[Check]", L"Fault module could not be determined"),
    "a freeze has no faulting module to look for");
  Require(AnyStartsWith(hang.recommendations, L"[Performance]"), "a freeze keeps the stutter advice");

  AnalysisResult manual{};
  manual.dump_path = L"C:\\Logs\\SkyrimDiag_Manual_20261012_102746_296.dmp";
  manual.freeze_analysis.has_analysis = true;
  manual.freeze_analysis.state_id = "freeze_ambiguous";
  BuildEvidenceAndSummary(manual, i18n::Language::kEnglish);
  Require(!AnyStartsWith(manual.recommendations, L"[Freeze]"), "no freeze-state advice for a running game");

  auto modal = MakeHang();
  modal.modal_dialog_wait.detected = true;
  modal.modal_dialog_wait.window_evidence = true;
  modal.modal_dialog_wait.dialog_title = L"SmoothCam.dll";
  skydiag::dump_tool::PluginRuleDiagnosis upkeep{};
  upkeep.rule_id = "ESL_SLOT_NEAR_LIMIT";
  upkeep.confidence_level = i18n::ConfidenceLevel::kLow;
  upkeep.recommendations = { L"[Optimization] Consider removing or merging unnecessary ESL plugins" };
  modal.plugin_diagnostics.push_back(upkeep);
  BuildEvidenceAndSummary(modal, i18n::Language::kEnglish);
  Require(!AnyStartsWith(modal.recommendations, L"[Optimization]"), "no load-order upkeep next to the dialog");
}

// The cell the player stood in (defined by a large location overhaul) is not
// a candidate; the character being processed is (2026-10-07 real crash).
void TestCellIsNotACandidate()
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261007_123742_440.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = L"SkyrimSE.exe";
  AnalysisResult::CrashLoggerModReference character{};
  character.esp_name = L"AE_StellarBlade_Doro.esp";
  character.best_object_type = L"Character*";
  character.best_location = L"RCX";
  character.relevance_score = 20;
  AnalysisResult::CrashLoggerModReference cell{};
  cell.esp_name = L"Lux.esp";
  cell.best_object_type = L"TESObjectCELL*";
  cell.best_location = L"RSP+328";
  cell.relevance_score = 7;
  r.crash_logger_object_refs = { character, cell };
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  bool hasCharacterPlugin = false;
  for (const auto& candidate : r.actionable_candidates) {
    Require(candidate.display_name != L"Lux.esp" && candidate.plugin_name != L"Lux.esp", "a cell is not a candidate");
    hasCharacterPlugin = hasCharacterPlugin || candidate.plugin_name == L"AE_StellarBlade_Doro.esp";
  }
  Require(hasCharacterPlugin, "the character's plugin still is");

  r.actionable_candidates.clear();
  for (const auto& key : skydiag::dump_tool::CollectHistoryCandidateKeys(r)) {
    Require(key.find("lux") == std::string::npos, "a cell is not a history candidate either");
  }
}

void TestCrashesAreUntouched()
{
  AnalysisResult r{};
  r.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261005_143810_399.dmp";
  r.exc_code = 0xC0000005u;
  r.fault_module_filename = L"SmoothCam.dll";
  r.blackbox_freeze_summary.open_menus = { L"Console" };
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  Require(!Contains(r.summary_sentence, L"Open at the time"), "crash summaries do not gain the freeze context");
  Require(!AnyStartsWith(r.recommendations, L"[Context]"), "crash checklists do not gain the freeze context");
}

// The report's callstack suspect line and the history entry show the grade
// the candidate list (and the quick answer's candidate) uses, not the
// callstack-only one; the callstack-only grade follows on the report line
// when it differs. A suspect with no candidate keeps its own grade.
void TestSuspectGradeFollowsTheCandidate()
{
  namespace fs = std::filesystem;
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    AnalysisResult r{};
    r.language = lang;
    r.suspects_from_stackwalk = true;
    skydiag::dump_tool::SuspectItem capped{};
    capped.confidence_level = i18n::ConfidenceLevel::kHigh;
    capped.confidence = i18n::ConfidenceText(lang, capped.confidence_level);
    capped.module_filename = L"Precision.dll";
    capped.score = 20;
    skydiag::dump_tool::SuspectItem alone{};
    alone.confidence_level = i18n::ConfidenceLevel::kLow;
    alone.confidence = i18n::ConfidenceText(lang, alone.confidence_level);
    alone.module_filename = L"Other.dll";
    alone.score = 3;
    r.suspects = { capped, alone };
    skydiag::dump_tool::ActionableCandidate candidate{};
    candidate.confidence_level = i18n::ConfidenceLevel::kMedium;
    candidate.confidence = i18n::ConfidenceText(lang, candidate.confidence_level);
    candidate.module_filename = L"precision.dll";
    r.actionable_candidates = { candidate };

    const auto summary = skydiag::dump_tool::BuildSummaryJson(r, fs::temp_directory_path(), L"stem", false);
    Require(summary["suspects"][0]["confidence"].get<std::string>() == WideToUtf8(capped.confidence),
      "the summary JSON keeps the callstack grade");
    const auto report = skydiag::dump_tool::BuildReportText(r, summary, false);
    const std::string cappedLine = "- [" + WideToUtf8(candidate.confidence) + "] Precision.dll score=20" +
      (en ? " (callstack alone: " : " (콜스택만 보면 ") + WideToUtf8(capped.confidence) + ")\n";
    Require(report.find(cappedLine) != std::string::npos, "the suspect line shows the candidate's grade");
    Require(report.find("- [" + WideToUtf8(alone.confidence) + "] Other.dll score=3\n") != std::string::npos,
      "a suspect with no candidate keeps its grade");

    const fs::path dir = fs::temp_directory_path() / "skydiag_suspect_grade_history_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path historyPath = dir / "crash_history.json";
    skydiag::dump_tool::AppendCrashHistoryEntry(
      historyPath, (dir / L"SkyrimDiag_Crash_20261201_122102_614.dmp").wstring(), "2026-12-01T03:21:02Z", r);
    std::ifstream in(historyPath, std::ios::binary);
    const auto history = nlohmann::json::parse(in);
    in.close();
    Require(history["entries"].size() == 1u &&
              history["entries"][0]["top_suspect"].get<std::string>() == "Precision.dll" &&
              history["entries"][0]["confidence"].get<std::string>() == WideToUtf8(candidate.confidence),
      "the history entry records the candidate's grade");
    fs::remove_all(dir, ec);
  }
}

skydiag::dump_tool::SuspectItem HistorySuspect(
  std::wstring_view module, std::uint32_t score, i18n::ConfidenceLevel confidence)
{
  skydiag::dump_tool::SuspectItem suspect{};
  suspect.module_filename = module;
  suspect.score = score;
  suspect.confidence_level = confidence;
  suspect.confidence = i18n::ConfidenceText(i18n::Language::kEnglish, confidence);
  return suspect;
}

nlohmann::json AppendAndReadHistoryEntry(
  const std::filesystem::path& path, const char* timestamp, AnalysisResult& r)
{
  skydiag::dump_tool::AppendCrashHistoryEntry(path, r.dump_path, timestamp, r);
  std::ifstream in(path, std::ios::binary);
  const auto history = nlohmann::json::parse(in);
  const auto& entry = history.at("entries").back();
  Require(entry.at("dump_file") == WideToUtf8(std::filesystem::path(r.dump_path).filename().wstring()),
    "history saved the new dump");
  return entry;
}

const skydiag::dump_tool::EvidenceItem& RequireSuspectEvidence(
  const AnalysisResult& r, std::wstring_view title, std::wstring_view details,
  i18n::Language lang, i18n::ConfidenceLevel confidence)
{
  const auto item = std::find_if(r.evidence.begin(), r.evidence.end(), [&](const auto& e) {
    return e.title == title;
  });
  Require(item != r.evidence.end(), "the suspect evidence has the expected title");
  Require(item->details == details, "the suspect evidence keeps the list of modules");
  Require(item->confidence_level == confidence && item->confidence == i18n::ConfidenceText(lang, confidence),
    "the suspect evidence has the expected confidence");
  return *item;
}

void TestFreezeWithoutModuleCauseEvidenceAndHistory()
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "skydiag_non_module_freeze_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const auto path = dir / "crash_history.json";
  const auto engineFixes = HistorySuspect(L"EngineFixes.dll", 12, i18n::ConfidenceLevel::kHigh);

  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto stackTitle = en ? L"Modules on the call stack (not cause candidates)"
                               : L"콜스택에서 본 모듈(원인 후보 아님)";
    auto gpu = MakeHang();
    gpu.suspects = { engineFixes };
    gpu.main_thread_wait.kind = "graphics_driver_wait";
    gpu.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
    BuildEvidenceAndSummary(gpu, lang);
    Require(gpu.quick_answer.kind == "freeze" && gpu.quick_answer.case_id == "gpu_driver" &&
              gpu.quick_answer.suspect_file == L"nvwgf2umx.dll",
      "the quick answer can name the driver file without blaming a stack plugin");
    RequireSuspectEvidence(gpu, stackTitle, engineFixes.module_filename, lang, i18n::ConfidenceLevel::kLow);
    const auto report = skydiag::dump_tool::BuildReportText(gpu, {}, false);
    Require(report.find(en ? "\nModules on the stack (callstack, not cause candidates):\n"
                           : "\n스택에서 본 모듈(callstack, 원인 후보 아님):\n") != std::string::npos,
      "the driver freeze report labels the stack modules as non-candidates");
    if (en) {
      const auto entry = AppendAndReadHistoryEntry(path, "2026-12-05T00:12:00Z", gpu);
      Require(entry.at("top_suspect") == "" && entry.at("confidence") == "",
        "driver freezes record no top suspect or grade");
      Require(entry.at("all_suspects") == std::vector<std::string>{ "EngineFixes.dll" },
        "the stack plugin is still recorded as seen");
    }

    auto waiting = MakeHang();
    waiting.suspects = { engineFixes };
    waiting.main_thread_wait.kind = "engine_wait";
    waiting.main_thread_wait.waiting_module = L"SkyrimSE.exe";
    BuildEvidenceAndSummary(waiting, lang);
    Require(waiting.quick_answer.case_id == "none", "the engine wait has no quick-answer lead");
    RequireSuspectEvidence(waiting, stackTitle, engineFixes.module_filename, lang, i18n::ConfidenceLevel::kLow);

    auto modal = MakeHang();
    modal.suspects = { engineFixes };
    modal.modal_dialog_wait.detected = true;
    BuildEvidenceAndSummary(modal, lang);
    Require(modal.quick_answer.case_id == "modal_dialog" && modal.quick_answer.suspect_file.empty(),
      "the dialog wait has no named module");
    RequireSuspectEvidence(modal, en ? L"Stack modules on the waiting main thread (not the hang cause)"
                                     : L"대기 중인 메인 스레드의 스택 모듈 (프리징 원인 아님)",
      engineFixes.module_filename, lang, i18n::ConfidenceLevel::kLow);
  }
  fs::remove_all(dir, ec);
}

void TestLoadingHistoryCountsPassiveHookOnlyAsAnAppearance()
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "skydiag_loading_top_history_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const fs::path path = dir / "crash_history.json";
  const auto skse = HistorySuspect(L"skse64_1_6_1170.dll", 8, i18n::ConfidenceLevel::kMedium);

  auto loading = MakeHang();
  loading.freeze_analysis.state_id = "loader_stall_likely";
  loading.suspects_from_stackwalk = false;
  loading.suspects = { skse };
  BuildEvidenceAndSummary(loading, i18n::Language::kEnglish);
  Require(loading.quick_answer.kind == "loading" && loading.quick_answer.case_id == "none",
    "loading scan has no quick-answer lead");
  const auto loadingEntry = AppendAndReadHistoryEntry(path, "2026-12-05T00:12:00Z", loading);
  Require(loadingEntry.at("top_suspect") == "" && loadingEntry.at("confidence") == "",
    "loading with no lead records no top suspect or grade");
  Require(loadingEntry.at("all_suspects") == std::vector<std::string>{ "skse64_1_6_1170.dll" },
    "the passive hook is still recorded as seen");
  Require(loadingEntry.at("candidate_keys").empty(), "loading without a lead records no repeat candidate keys");
  const auto loadingReport = skydiag::dump_tool::BuildReportText(loading, {}, false);
  Require(loadingReport.find("\nModules on the stack (stack scan, not cause candidates):\n") != std::string::npos,
    "the loading report labels the stack scan as non-candidates");

  AnalysisResult crash{};
  crash.dump_path = L"C:\\Logs\\SkyrimDiag_Crash_20261205_001300_000.dmp";
  crash.exc_code = 0xC0000005u;
  crash.suspects = { skse, HistorySuspect(L"A.dll", 2, i18n::ConfidenceLevel::kLow) };
  BuildEvidenceAndSummary(crash, i18n::Language::kEnglish);
  Require(crash.quick_answer.kind == "crash", "the second dump is a crash");
  const auto crashEntry = AppendAndReadHistoryEntry(path, "2026-12-05T00:13:00Z", crash);
  Require(crashEntry.at("top_suspect") == "skse64_1_6_1170.dll", "the crash still records the first suspect");
  Require(crashEntry.at("confidence") == WideToUtf8(skse.confidence), "the crash still records the first suspect's grade");
  RequireSuspectEvidence(crash, L"Top suspect (stack-scan-based)", L"A.dll, skse64_1_6_1170.dll",
    i18n::Language::kEnglish, i18n::ConfidenceLevel::kLow);
  const auto crashReport = skydiag::dump_tool::BuildReportText(crash, {}, false);
  Require(crashReport.find("\nSuspects (stack scan):\n") != std::string::npos,
    "the crash report keeps the suspect heading");

  skydiag::dump_tool::CrashHistory history;
  Require(history.LoadFromFile(path) && history.Size() == 2u, "both dumps were saved");
  const auto stats = history.GetModuleStats();
  const auto skseStats = std::find_if(stats.begin(), stats.end(), [](const auto& module) {
    return module.module_name == "skse64_1_6_1170.dll";
  });
  Require(skseStats != stats.end() && skseStats->as_top_suspect == 1u && skseStats->total_appearances == 2u,
    "the passive hook appears in both dumps but is the top suspect only in the crash");
  fs::remove_all(dir, ec);
}

void TestFreezeHistoryUsesTheQuickAnswerSuspect()
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "skydiag_freeze_top_history_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const fs::path path = dir / "crash_history.json";
  const auto exampleMod = HistorySuspect(L"ExampleMod.dll", 2, i18n::ConfidenceLevel::kLow);

  auto scan = MakeHang();
  scan.suspects_from_stackwalk = false;
  scan.suspects = { HistorySuspect(L"skse64_1_6_1170.dll", 8, i18n::ConfidenceLevel::kMedium), exampleMod };
  BuildEvidenceAndSummary(scan, i18n::Language::kEnglish);
  Require(scan.quick_answer.kind == "freeze" && scan.quick_answer.case_id == "suspect" &&
            scan.quick_answer.suspect_file == exampleMod.module_filename,
    "the quick answer names the mod from the pointer scan");
  const auto scanEntry = AppendAndReadHistoryEntry(path, "2026-12-05T00:12:00Z", scan);
  Require(scanEntry.at("top_suspect") == WideToUtf8(scan.quick_answer.suspect_file),
    "pointer-scan history names the same module as the quick answer");
  Require(scanEntry.at("confidence") == WideToUtf8(exampleMod.confidence),
    "the pointer-scan suspect keeps its own grade when there is no actionable candidate");

  auto walked = MakeHang();
  walked.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261205_001300_000.dmp";
  auto stackTop = HistorySuspect(L"FirstOnStack.dll", 20, i18n::ConfidenceLevel::kMedium);
  stackTop.first_depth = 0;
  walked.suspects = { stackTop, exampleMod };
  walked.main_thread_wait.kind = "engine_wait";
  walked.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  walked.main_thread_wait.blocked_thread_tid = 19588;
  walked.main_thread_wait.blocked_module = L"EXAMPLEMOD.dll";
  walked.main_thread_wait.blocked_state = "engine_call_from_plugin";
  BuildEvidenceAndSummary(walked, i18n::Language::kEnglish);
  Require(walked.quick_answer.kind == "freeze" && walked.quick_answer.case_id == "blocked_thread" &&
            walked.quick_answer.suspect_file == L"EXAMPLEMOD.dll" && walked.quick_answer.likelihood == "medium",
    "the quick answer names the blocked thread's module over the first stack suspect");
  RequireSuspectEvidence(walked, L"Top suspect (callstack-based)", L"ExampleMod.dll, FirstOnStack.dll",
    i18n::Language::kEnglish, i18n::ConfidenceLevel::kMedium);
  Require(walked.suspects.front().module_filename == stackTop.module_filename,
    "the stack array keeps its original order");
  Require(walked.actionable_candidates.size() == 1u, "the blocked module has an actionable candidate");
  const auto walkedEntry = AppendAndReadHistoryEntry(path, "2026-12-05T00:13:00Z", walked);
  Require(walkedEntry.at("top_suspect") == WideToUtf8(exampleMod.module_filename),
    "history names the quick answer's module, spelled as in the suspects");
  Require(walkedEntry.at("confidence") == WideToUtf8(walked.actionable_candidates.front().confidence),
    "history uses the blocked module's actionable candidate grade");

  auto waiting = MakeHang();
  waiting.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261205_001400_000.dmp";
  waiting.suspects_from_stackwalk = false;
  waiting.suspects = { exampleMod };
  waiting.main_thread_wait.kind = "engine_wait";
  waiting.main_thread_wait.waiting_module = L"SkyrimSE.exe";
  BuildEvidenceAndSummary(waiting, i18n::Language::kEnglish);
  Require(waiting.quick_answer.kind == "freeze" && waiting.quick_answer.case_id == "none",
    "the engine-waiting main thread's scan produces no quick-answer lead");
  const auto waitingEntry = AppendAndReadHistoryEntry(path, "2026-12-05T00:14:00Z", waiting);
  Require(waitingEntry.at("top_suspect") == "" && waitingEntry.at("confidence") == "",
    "history leaves the top suspect and grade empty even when the scan saw a mod");

  auto noCandidate = walked;
  noCandidate.dump_path = L"C:\\Logs\\SkyrimDiag_Hang_20261205_001500_000.dmp";
  noCandidate.actionable_candidates.clear();
  const auto noCandidateEntry = AppendAndReadHistoryEntry(path, "2026-12-05T00:15:00Z", noCandidate);
  Require(noCandidateEntry.at("top_suspect") == WideToUtf8(exampleMod.module_filename) &&
            noCandidateEntry.at("confidence") == WideToUtf8(i18n::ConfidenceText(walked.language, i18n::ConfidenceLevel::kMedium)),
    "history keeps the module spelling and records the quick answer's grade");
  fs::remove_all(dir, ec);
}

std::filesystem::path MakeIsolatedHistoryDir()
{
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = std::filesystem::temp_directory_path() /
    ("skydiag_freeze_history_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
  Require(std::filesystem::create_directory(dir), "create an isolated history directory");
  return dir;
}

void TestFreezeHistoryMatchesUnicodeModuleSpellings()
{
  namespace fs = std::filesystem;
  const auto dir = MakeIsolatedHistoryDir();
  const auto path = dir / "crash_history.json";
  const auto stackSuspect = HistorySuspect(L"\u00C4rger.dll", 5, i18n::ConfidenceLevel::kLow);
  const std::wstring answerFile = L"\u00E4rger.dll";

  skydiag::dump_tool::CrashHistory history;
  skydiag::dump_tool::CrashHistoryEntry earlier{};
  earlier.timestamp_utc = "2026-12-05T00:11:00Z";
  earlier.dump_file = "older.dmp";
  earlier.top_suspect = WideToUtf8(answerFile);
  earlier.all_suspects = { earlier.top_suspect };
  history.AddEntry(std::move(earlier));
  Require(history.SaveToFile(path), "older Unicode module entry was saved");

  auto r = MakeHang();
  r.suspects = { stackSuspect };
  r.quick_answer.kind = "freeze";
  r.quick_answer.case_id = "blocked_thread";
  r.quick_answer.suspect_file = answerFile;
  r.quick_answer.likelihood = "high";
  const auto entry = AppendAndReadHistoryEntry(path, "2026-12-05T00:12:00Z", r);
  Require(entry.at("top_suspect") == WideToUtf8(stackSuspect.module_filename) &&
            entry.at("all_suspects").size() == 1u,
    "the Unicode quick-answer name picks the stack spelling");
  Require(entry.at("confidence") == "High", "history records the quick answer's grade");
  Require(history.LoadFromFile(path), "history with both spellings reloads");
  const auto modules = history.GetModuleStats();
  Require(modules.size() == 1u && modules.front().module_name == WideToUtf8(stackSuspect.module_filename) &&
            modules.front().as_top_suspect == 2u && modules.front().total_appearances == 2u,
    "statistics group both spellings and display the newer spelling");
  fs::remove_all(dir);
}

void TestFreezeHistoryRecordsLikelihoodWithoutActionableCandidate()
{
  const auto dir = MakeIsolatedHistoryDir();
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    auto r = MakeLockOwnerWait(/*confirmed=*/true, L"OWNER.dll");
    r.suspects = { HistorySuspect(L"Owner.dll", 3, i18n::ConfidenceLevel::kLow) };
    r.suspects.front().confidence = i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kLow);
    BuildEvidenceAndSummary(r, lang);
    Require(r.actionable_candidates.empty() && r.quick_answer.case_id == "lock_owner" &&
              r.quick_answer.suspect_file == L"OWNER.dll" && r.quick_answer.likelihood == "medium" &&
              r.suspects.size() == 1u &&
              r.suspects.front().confidence_level == i18n::ConfidenceLevel::kLow,
      "a confirmed lock owner has a Medium quick answer, a Low stack grade and no actionable candidate");
    const auto path = dir / (lang == i18n::Language::kEnglish ? "history-en.json" : "history-ko.json");
    const auto entry = AppendAndReadHistoryEntry(path, "2026-12-05T00:12:00Z", r);
    Require(entry.at("top_suspect") == "Owner.dll" &&
              entry.at("confidence") == WideToUtf8(i18n::ConfidenceText(lang, i18n::ConfidenceLevel::kMedium)),
      "history uses the stack spelling and the localized quick answer grade");
  }
  std::filesystem::remove_all(dir);
}

void TestLockOwnerOutsideStackLeavesStackModulesAsContext()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeLockOwnerWait(/*confirmed=*/true, L"Owner.dll");
    r.suspects = { HistorySuspect(L"FirstOnStack.dll", 20, i18n::ConfidenceLevel::kHigh) };
    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.case_id == "lock_owner" && r.quick_answer.suspect_file == L"Owner.dll" &&
              r.quick_answer.likelihood == "medium",
      "the quick answer names the lock owner outside the stack list");
    RequireSuspectEvidence(r, en ? L"Modules on the call stack (not cause candidates)"
                                 : L"콜스택에서 본 모듈(원인 후보 아님)",
      L"FirstOnStack.dll", lang, i18n::ConfidenceLevel::kLow);
    const auto report = skydiag::dump_tool::BuildReportText(r, {}, false);
    Require(report.find(en ? "\nModules on the stack (callstack, not cause candidates):\n"
                           : "\n스택에서 본 모듈(callstack, 원인 후보 아님):\n") != std::string::npos,
      "the report marks the stack list as context for an off-stack lock owner");
    Require(report.find(en ? "- [Low] Modules on the call stack (not cause candidates)"
                           : "- [낮음] 콜스택에서 본 모듈(원인 후보 아님)") != std::string::npos,
      "the off-stack case keeps the Low evidence heading in the report");
  }
}

std::size_t CountModuleNameOccurrences(std::wstring_view text, std::wstring_view module)
{
  const auto foldedText = skydiag::InvariantLower(text);
  const auto foldedModule = skydiag::InvariantLower(module);
  std::size_t count = 0;
  for (auto pos = foldedText.find(foldedModule); pos != std::wstring::npos;
       pos = foldedText.find(foldedModule, pos + foldedModule.size())) {
    ++count;
  }
  return count;
}

void TestFreezeCandidateDisplaysQuickAnswerLikelihood()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    auto r = MakeLockOwnerWait(/*confirmed=*/true, L"OWNER.dll");
    r.suspects = {
      HistorySuspect(L"FirstOnStack.dll", 20, i18n::ConfidenceLevel::kHigh),
      HistorySuspect(L"Owner.dll", 3, i18n::ConfidenceLevel::kLow),
      HistorySuspect(L"owner.dll", 2, i18n::ConfidenceLevel::kLow),
    };
    for (auto& suspect : r.suspects) {
      suspect.confidence = i18n::ConfidenceText(lang, suspect.confidence_level);
    }
    BuildEvidenceAndSummary(r, lang);
    Require(r.quick_answer.case_id == "lock_owner" && r.quick_answer.suspect_file == L"OWNER.dll" &&
              r.quick_answer.likelihood == "medium",
      "the quick answer grades the lock owner Medium despite the Low stack score");
    const auto& evidence = RequireSuspectEvidence(r, en ? L"Top suspect (callstack-based)" : L"콜스택 기반 유력 후보",
      L"Owner.dll, FirstOnStack.dll", lang, i18n::ConfidenceLevel::kMedium);
    Require(CountModuleNameOccurrences(evidence.details, r.quick_answer.suspect_file) == 1u,
      "the evidence lists the named file once regardless of case");

    const auto report = skydiag::dump_tool::BuildReportText(r, {}, false);
    Require(report.find(en ? "- [Medium] Top suspect (callstack-based)\n  Owner.dll, FirstOnStack.dll\n"
                           : "- [중간] 콜스택 기반 유력 후보\n  Owner.dll, FirstOnStack.dll\n") != std::string::npos,
      "the report evidence heading uses the quick answer's grade");
    const auto suspects = report.find(en ? "\nSuspects (callstack):\n- [Medium] Owner.dll"
                                         : "\n후보(callstack):\n- [중간] Owner.dll");
    Require(suspects != std::string::npos, "the report's stack candidate list starts with the named file at Medium");
    const auto stackList = std::string_view(report).substr(suspects);
    const auto section = skydiag::dump_tool::Utf8ToWide(stackList.substr(0, stackList.find("\n\n", 1)));
    Require(CountModuleNameOccurrences(section, r.quick_answer.suspect_file) == 1u,
      "the report's stack candidate list displays the named file once regardless of case");
    Require(r.suspects.size() == 3u && r.suspects.front().module_filename == L"FirstOnStack.dll" &&
              r.suspects[1].confidence_level == i18n::ConfidenceLevel::kLow,
      "display keeps the stack array's original order and grade for other consumers");
  }
}

void TestFreezeCandidateMergesSameNamedCopiesFromDifferentPaths()
{
  auto r = MakeLockOwnerWait(/*confirmed=*/true, L"OWNER.dll");
  const auto lang = i18n::Language::kEnglish;
  const std::wstring firstPath = LR"(C:\Mods\First\Owner.dll)";
  const std::wstring secondPath = LR"(C:\Mods\Second\Owner.dll)";
  auto firstCopy = HistorySuspect(L"Owner.dll", 3, i18n::ConfidenceLevel::kLow);
  firstCopy.module_path = firstPath;
  firstCopy.confidence = i18n::ConfidenceText(lang, firstCopy.confidence_level);
  auto samePath = firstCopy;
  samePath.module_filename = L"owner.dll";
  samePath.module_path = skydiag::InvariantLower(firstPath);
  auto secondCopy = samePath;
  secondCopy.module_path = secondPath;
  r.suspects = { HistorySuspect(L"FirstOnStack.dll", 20, i18n::ConfidenceLevel::kHigh),
                 firstCopy, samePath, secondCopy };
  BuildEvidenceAndSummary(r, lang);

  Require(r.quick_answer.case_id == "lock_owner" && r.quick_answer.suspect_file == L"OWNER.dll",
    "the quick answer names the module shared by both copies");
  RequireSuspectEvidence(r, L"Top suspect (callstack-based)",
    L"Owner.dll, FirstOnStack.dll",
    lang, i18n::ConfidenceLevel::kMedium);

  const auto report = skydiag::dump_tool::BuildReportText(r, {}, false);
  const auto suspectsStart = report.find("\nSuspects (callstack):\n- [Medium] Owner.dll");
  Require(suspectsStart != std::string::npos, "the report leads with the promoted stack copy");
  const auto tail = std::string_view(report).substr(suspectsStart);
  const auto section = tail.substr(0, tail.find("\n\n", 1));
  Require(section.find("path=" + WideToUtf8(firstPath)) != std::string_view::npos &&
          section.find("- [Low] owner.dll") == std::string_view::npos &&
          section.find("path=" + WideToUtf8(secondPath)) == std::string_view::npos &&
          section.find("path=" + WideToUtf8(samePath.module_path)) == std::string_view::npos,
    "the report skips all copies with the same filename as the promoted copy");
}

void TestThreadDumpHistoryRecordsTheNamedModule()
{
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "skydiag_thread_dump_history_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const auto path = dir / "crash_history.json";

  auto r = MakeHang();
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
  BuildEvidenceAndSummary(r, i18n::Language::kEnglish);
  Require(r.quick_answer.case_id == "crash_logger_thread_dump" && r.quick_answer.likelihood == "high" &&
            r.quick_answer.suspect_file == L"CrashLogger.dll",
    "the quick answer names the Crash Logger thread dump with high likelihood");
  Require(r.actionable_candidates.empty() && r.suspects.size() == 1u &&
            r.suspects.front().module_filename == L"CommunityShaders.dll",
    "the named module has no actionable candidate or matching stack suspect");

  const auto entry = AppendAndReadHistoryEntry(path, "2026-12-05T00:12:00Z", r);
  Require(entry.at("top_suspect") == "CrashLogger.dll" && entry.at("confidence") == "High",
    "history records the quick answer's module and grade");
  Require(entry.at("all_suspects") == std::vector<std::string>{ "CommunityShaders.dll", "CrashLogger.dll" },
    "the named module is counted as an appearance alongside the stack suspect");

  skydiag::dump_tool::CrashHistory history;
  Require(history.LoadFromFile(path) && history.Size() == 1u, "the thread dump history was saved");
  const auto stats = history.GetModuleStats();
  const auto crashLogger = std::find_if(stats.begin(), stats.end(), [](const auto& module) {
    return module.module_name == "CrashLogger.dll";
  });
  Require(crashLogger != stats.end() && crashLogger->total_appearances == 1u && crashLogger->as_top_suspect == 1u,
    "the named module has one appearance and one first place");
  fs::remove_all(dir, ec);
}

// The driver answer is the same whether the capture caught the driver waiting
// or running; only the words differ (ADR-0009, 2026-12-22).
void TestRunningInsideTheGraphicsDriverPointsAtTheDriver()
{
  for (const auto lang : { i18n::Language::kEnglish, i18n::Language::kKorean }) {
    const bool en = lang == i18n::Language::kEnglish;
    const auto build = [&](const char* kind) {
      auto r = MakeHang();
      // The outermost plugin, which the freeze of 2026-12-22 was blamed on.
      r.suspects.push_back(HistorySuspect(L"BerserkerFrenzyInput.dll", 1, i18n::ConfidenceLevel::kLow));
      r.main_thread_wait.kind = kind;
      r.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
      r.main_thread_wait.path_modules = { L"CommunityShaders.dll", L"BerserkerFrenzyInput.dll" };
      BuildEvidenceAndSummary(r, lang);
      return r;
    };
    const auto r = build("graphics_driver_running");
    const auto& answer = r.quick_answer;
    Require(answer.case_id == "gpu_driver" && answer.suspect_file == L"nvwgf2umx.dll", "the driver leads");
    Require(answer.action == build("graphics_driver_wait").quick_answer.action, "the advice is the driver's");
    const std::wstring_view waitingWord = en ? L"waiting" : L"대기";
    const std::wstring_view waitedWord = en ? L"waited" : L"기다리";
    const auto saysRunning = [&](const std::wstring& text) {
      return Contains(text, en ? L"running code" : L"코드를 실행") && !Contains(text, waitingWord) &&
             !Contains(text, waitedWord);
    };
    Require(saysRunning(answer.why_not_certain), "the doubt says the driver was running");
    Require(Contains(r.summary_sentence, L"nvwgf2umx.dll") && saysRunning(r.summary_sentence),
      "the conclusion says so too");
    Require(!Contains(r.summary_sentence, L"BerserkerFrenzyInput.dll"), "no plugin is named in the conclusion");
    Require(r.actionable_candidates.empty(), "plugins on the driver's call path are no candidates");
    const auto next = SelectNextActionIndex(r.recommendations);
    Require(next != std::wstring::npos && r.recommendations[next].rfind(en ? L"[Main thread]" : L"[메인 스레드]", 0) == 0 &&
              Contains(r.recommendations[next], L"nvwgf2umx.dll") && saysRunning(r.recommendations[next]),
      "the next action is the driver advice");
    bool hasEvidence = false;
    for (const auto& e : r.evidence) {
      hasEvidence = hasEvidence || (Contains(e.title, en ? L"inside the graphics driver" : L"그래픽 드라이버 안에서") &&
                                     saysRunning(e.title));
    }
    Require(hasEvidence, "the evidence names the driver");
    Require(skydiag::dump_tool::CollectHistoryCandidateKeys(r).empty(), "bystanders are not history candidates");
  }

  // The bucket stays the stack's, so the key matches what earlier versions wrote.
  const auto bucket = [](const char* kind) {
    auto r = MakeHang();
    r.main_thread_wait.kind = kind;
    r.main_thread_wait.waiting_module = L"nvwgf2umx.dll";
    r.stackwalk_primary_frames = { L"frame" };
    r.stackwalk_primary_bucket_frames = { { L"nvwgf2umx.dll", 0x10 } };
    skydiag::dump_tool::internal::ComputeCrashBucket(r);
    return r.crash_bucket_key;
  };
  Require(bucket("graphics_driver_running") == bucket("running"), "an older history entry still matches");
}

}  // namespace

int main()
{
  try {
    TestBlackboxGameState();
    TestEngineWaitWithConsoleOpen();
    TestGraphicsDriverWaitAfterPause();
    TestRunningInsideTheGraphicsDriverPointsAtTheDriver();
    TestEngineGpuQueryPoll();
    TestOtherThreadSuspectsKeepTheirSignal();
    TestStallOutranksTheWaitAdvice();
    TestThreadGroupDoesNotDenyAReportedWctCycle();
    TestStallOutranksTheWaitSummary();
    TestLockOwnerWaitLeadsTheReport();
    TestDriverErrorAroundAGpuFreeze();
    TestMainThreadFromEvents();
    TestReportKeepsRecentEvents();
    TestFreezesGroupByTheMainThreadWait();
    TestLockOwnerFreezesGroupByTheOwner();
    TestFreezeEpisodes();
    TestHistoryFollowsTheRekeyedBucket();
    TestHistoryThatDoesNotLoadIsKept();
    TestFailedOptionalStepLeavesNoHalfResult();
    TestLockOwnerStatesHaveNoStackCandidates();
    TestBystanderStackIsNotRecordedInHistory();
    TestSummaryKeepsPluginCountsOnly();
    TestAdviceFitsTheCapture();
    TestCellIsNotACandidate();
    TestCrashesAreUntouched();
    TestSuspectGradeFollowsTheCandidate();
    TestFreezeWithoutModuleCauseEvidenceAndHistory();
    TestLoadingHistoryCountsPassiveHookOnlyAsAnAppearance();
    TestFreezeHistoryUsesTheQuickAnswerSuspect();
    TestFreezeHistoryMatchesUnicodeModuleSpellings();
    TestFreezeHistoryRecordsLikelihoodWithoutActionableCandidate();
    TestLockOwnerOutsideStackLeavesStackModulesAsContext();
    TestFreezeCandidateDisplaysQuickAnswerLikelihood();
    TestFreezeCandidateMergesSameNamedCopiesFromDifferentPaths();
    TestThreadDumpHistoryRecordsTheNamedModule();
    std::puts("freeze context report tests passed");
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
