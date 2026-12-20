#include "AnalyzerInternals.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "MinidumpUtil.h"
#include "SkyrimDiagCloseRequest.h"
#include "SkyrimDiagSaveLoad.h"
#include "SkyrimDiagShared.h"
#include "Utf.h"

namespace skydiag::dump_tool::internal {
namespace {

// Vanilla menus a player opens on purpose. HUD widgets and overlays (Cursor
// Menu, TrueHUD, casting bars, ...) stay open all session and say nothing.
constexpr std::wstring_view kGameMenus[] = {
  L"Console", L"TweenMenu", L"InventoryMenu", L"MagicMenu", L"MapMenu", L"Journal Menu", L"ContainerMenu",
  L"BarterMenu", L"GiftMenu", L"Book Menu", L"Dialogue Menu", L"Crafting Menu", L"Lockpicking Menu",
  L"Sleep/Wait Menu", L"StatsMenu", L"FavoritesMenu", L"LevelUp Menu", L"Training Menu", L"MessageBoxMenu",
  L"Main Menu", L"Loading Menu", L"RaceSex Menu", L"Tutorial Menu", L"Creation Club Menu", L"Mod Manager Menu",
  L"Credits Menu",
};

bool IsGameMenuName(const std::wstring& name)
{
  return std::find(std::begin(kGameMenus), std::end(kGameMenus), name) != std::end(kGameMenus);
}

// A main-thread gap this long is the PC sleeping or the game minimized, not a
// stutter the player sat through.
constexpr double kPauseGapMs = 300000.0;

void AddGameStateContext(const std::vector<EventRow>& events, double lastMs, BlackboxFreezeSummary& summary)
{
  std::vector<std::pair<std::wstring, double>> open;  // menu, opened at
  double lastLoadEndMs = -1.0;
  for (const auto& event : events) {
    if (event.t_ms > lastMs) {
      continue;
    }
    switch (static_cast<skydiag::EventType>(event.type)) {
      case skydiag::EventType::kMenuOpen: {
        const auto name = DecodePackedShortText(event.b, event.c, event.d);
        if (IsGameMenuName(name) &&
            std::none_of(open.begin(), open.end(), [&](const auto& entry) { return entry.first == name; })) {
          open.emplace_back(name, event.t_ms);
        }
        break;
      }
      case skydiag::EventType::kMenuClose: {
        const auto name = DecodePackedShortText(event.b, event.c, event.d);
        open.erase(
          std::remove_if(open.begin(), open.end(), [&](const auto& entry) { return entry.first == name; }),
          open.end());
        break;
      }
      case skydiag::EventType::kLoadEnd:
        lastLoadEndMs = std::max(lastLoadEndMs, event.t_ms);
        break;
      case skydiag::EventType::kPerfHitch: {
        const auto gapMs = static_cast<double>(event.a);
        if (gapMs >= kPauseGapMs && gapMs / 1000.0 > summary.pause_gap_seconds) {
          summary.pause_gap_seconds = gapMs / 1000.0;
          summary.pause_gap_ended_seconds_before = std::max(0.0, (lastMs - event.t_ms) / 1000.0);
        }
        break;
      }
      default:
        break;
    }
  }
  for (const auto& [name, _] : open) {
    summary.open_menus.push_back(name);
  }
  if (lastLoadEndMs >= 0.0) {
    summary.seconds_since_load_end = std::max(0.0, (lastMs - lastLoadEndMs) / 1000.0);
  }
}

}  // namespace

ForcedCloseInfo DetectForcedClose(const std::vector<EventRow>& events, std::optional<double> crashTimeMs)
{
  skydiag::ForcedCloseScanner scanner;
  for (const auto& event : events) {
    if (crashTimeMs && event.t_ms > *crashTimeMs) {
      continue;
    }
    if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCloseRequest)) {
      scanner.AddCloseRequest(event.t_ms, event.a, event.d);
    } else if (!crashTimeMs && event.type == static_cast<std::uint16_t>(skydiag::EventType::kCrash)) {
      scanner.AddCrash(event.t_ms);
    }
  }
  if (crashTimeMs) {
    scanner.AddCrash(*crashTimeMs);
  }
  const auto match = scanner.Result();
  ForcedCloseInfo info{};
  if (match.matched()) {
    info.detected = true;
    info.kind = skydiag::CloseRequestKindId(match.kind);
    info.seconds_before_crash = match.msBeforeCrash / 1000.0;
    info.from_quit_flag = match.fromQuitFlag;
  }
  return info;
}

QuitBeforeFreezeInfo DetectQuitRequest(const std::vector<EventRow>& events)
{
  QuitBeforeFreezeInfo info{};
  for (const auto& event : events) {
    if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCloseRequest) &&
        skydiag::IsQuitFlagCloseRequestEvent(event.a, event.d)) {
      info.detected = true;
      info.kind = skydiag::CloseRequestKindId(static_cast<skydiag::CloseRequestKind>(event.a));
    }
  }
  return info;
}

void DetectSlowShutdown(bool hangLike, AnalysisResult& out)
{
  out.quit_before_freeze = {};
  out.freeze_close = {};
  if (!hangLike || out.exc_code || out.is_filtered_clean_exit || out.incident_capture_kind == "manual") return;

  const EventRow* firstQuit = nullptr;
  const EventRow* latestClose = nullptr;
  for (const auto& event : out.events) {
    if (event.type != static_cast<std::uint16_t>(skydiag::EventType::kCloseRequest) ||
        !skydiag::IsCloseRequestKind(event.a)) continue;
    if (!latestClose || event.t_ms > latestClose->t_ms) latestClose = &event;
    if (skydiag::IsQuitFlagCloseRequestEvent(event.a, event.d) &&
        (!firstQuit || event.t_ms < firstQuit->t_ms)) firstQuit = &event;
  }
  if (!latestClose) return;
  const auto wct = TryParseWctFreezeSummary(out.wct_json_utf8);
  if (wct && wct->capture_kind == "manual") return;
  // Once the game has quit, later close messages are part of that shutdown.
  const auto& request = firstQuit ? *firstQuit : *latestClose;
  auto& context = out.freeze_close;
  context.quit_flag = firstQuit != nullptr;
  context.kind = skydiag::CloseRequestKindId(static_cast<skydiag::CloseRequestKind>(request.a));
  context.relation = firstQuit ? "quit_time_unknown" : "close_only";
  if (out.has_blackbox && !out.blackbox_heartbeat_not_started && out.blackbox_last_heartbeat_ms >= 0 &&
      wct && wct->capture_kind == "hang" && wct->heartbeat_age_known && wct->thresholdSec &&
      wct->secondsSinceHeartbeat >= wct->thresholdSec && request.t_ms > 0) {
    context.threshold_sec = wct->thresholdSec;
    context.seconds_after_heartbeat = (request.t_ms - out.blackbox_last_heartbeat_ms) / 1000.0;
    if (skydiag::CloseAfterHangThreshold(*context.seconds_after_heartbeat, context.threshold_sec)) {
      context.relation = "close_after_stall";
      return;
    }
    if (firstQuit) context.relation = "quit_within_threshold";
  }
  out.quit_before_freeze = DetectQuitRequest(out.events);
}

bool KeepsOutOfCrashHistory(const AnalysisResult& out)
{
  // ADR-0045: Crash Logger's own fault is no crash of the game or a mod,
  // unless another crash came with it (ADR-0036): this dump then holds the
  // history's only record of the incident.
  return out.is_filtered_clean_exit || out.forced_close.detected || out.process_exit.detected ||
         out.quit_before_freeze.detected ||
         (out.crash_logger_freeze_dump_fault && !out.incident_second_fault.has_value());
}

std::wstring DecodeSaveLoadName(std::uint64_t b, std::uint64_t c, std::uint64_t d)
{
  char buf[sizeof(b) * 3]{};
  std::memcpy(buf, &b, sizeof(b));
  std::memcpy(buf + sizeof(b), &c, sizeof(c));
  std::memcpy(buf + sizeof(b) * 2, &d, sizeof(d));
  return Utf8OrAnsiToWide(std::string_view(buf, strnlen(buf, skydiag::kSaveNameTextBytes)));
}

SaveLoadInfo DetectSaveLoad(const std::vector<EventRow>& events, std::optional<double> crashTimeMs)
{
  SaveLoadInfo info{};
  double startedMs = 0.0;
  double lastMs = 0.0;
  double crashMs = -1.0;
  // Saves this session loaded, newest last: a failing load can say another
  // one loaded (loaded_saves.json says when, if the helper kept it).
  std::vector<std::pair<std::string, std::wstring>> loaded;
  for (const auto& event : events) {
    if (crashTimeMs && event.t_ms > *crashTimeMs) {
      continue;
    }
    lastMs = std::max(lastMs, event.t_ms);
    switch (static_cast<skydiag::EventType>(event.type)) {
      case skydiag::EventType::kSaveLoadStart: {
        info = SaveLoadInfo{};
        info.seen = true;
        info.in_progress = true;
        info.name = DecodeSaveLoadName(event.b, event.c, event.d);
        info.key = skydiag::SaveKeyHex(event.a);
        info.start_event = event.i;
        startedMs = event.t_ms;
        crashMs = -1.0;
        break;
      }
      case skydiag::EventType::kSaveLoadEnd:
        if (event.a == static_cast<std::uint64_t>(skydiag::SaveLoadResult::kNewGame)) {
          info = SaveLoadInfo{};  // a new game: no save is in play
        } else if (info.seen && event.t_ms >= startedMs) {
          info.in_progress = false;
          if (event.a == static_cast<std::uint64_t>(skydiag::SaveLoadResult::kLoaded) && !info.key.empty()) {
            loaded.emplace_back(info.key, info.name);
          }
        }
        break;
      case skydiag::EventType::kCrash:
        if (!crashTimeMs && info.in_progress && event.t_ms >= startedMs) {
          crashMs = event.t_ms;
        }
        break;
      default:
        break;
    }
  }
  if (info.in_progress) {
    if (crashTimeMs) {
      crashMs = *crashTimeMs;
    }
    info.timed_to_crash = crashMs >= 0.0;
    info.seconds_loading = std::max(0.0, ((info.timed_to_crash ? crashMs : lastMs) - startedMs) / 1000.0);
    for (auto it = loaded.rbegin(); it != loaded.rend() && !info.key.empty(); ++it) {
      if (it->first != info.key) {
        info.other_loaded_name = it->second;
        info.other_loaded_this_session = true;
        break;
      }
    }
  }
  return info;
}

std::string SaveLoadAttemptKey(const AnalysisResult& r)
{
  if (!r.save_load.seen) {
    return {};
  }
  return skydiag::SaveLoadAttemptKey(r.pid, r.blackbox_start_qpc, r.save_load.start_event);
}

std::string SaveLoadFailurePlace(const AnalysisResult& r)
{
  if (r.exc_code == 0u) {
    return r.crash_bucket_key.empty() ? std::string{} : "freeze|" + WideToUtf8(r.crash_bucket_key);
  }
  char code[16]{};
  std::snprintf(code, sizeof(code), "0x%08x", r.exc_code);
  if (!r.fault_module_filename.empty()) {
    char offset[24]{};
    std::snprintf(offset, sizeof(offset), "+0x%llx", static_cast<unsigned long long>(r.fault_module_offset));
    return std::string(code) + "|" + WideToUtf8(minidump::WideLower(r.fault_module_filename)) + offset;
  }
  const auto& fault = r.fault_instruction;
  if (fault.verdict.empty()) {
    return {};
  }
  return std::string(code) + "|" + fault.verdict + "|" + fault.access + "|" + fault.target_state;
}

bool CountsAsFailedLoad(const AnalysisResult& r)
{
  return r.save_load.in_progress && !r.save_load.key.empty() && !r.is_filtered_clean_exit &&
         !r.forced_close.detected && !r.process_exit.detected &&
         (r.is_crash_like || (r.is_hang_like && !r.is_manual_capture));
}

BlackboxFreezeSummary BuildBlackboxFreezeSummary(
  const std::vector<EventRow>& events,
  bool loadingContext,
  double lastHeartbeatMs,
  std::optional<double> captureMs)
{
  BlackboxFreezeSummary summary{};
  summary.loading_window = loadingContext;
  if (events.empty()) {
    return summary;
  }

  double maxMs = 0.0;
  for (const auto& event : events) {
    maxMs = std::max(maxMs, event.t_ms);
  }
  const double windowMs = loadingContext ? 8000.0 : 5000.0;
  const double cutoffMs = std::max(0.0, captureMs.value_or(maxMs) - windowMs);

  std::unordered_map<std::wstring, std::uint32_t> moduleHits;
  for (const auto& event : events) {
    if (event.t_ms < cutoffMs || (captureMs && event.t_ms > *captureMs)) {
      continue;
    }

    switch (static_cast<skydiag::EventType>(event.type)) {
      case skydiag::EventType::kModuleLoad: {
        ++summary.recent_module_loads;
        const auto moduleName = DecodePackedShortText(event.b, event.c, event.d, /*isUtf8=*/true);
        if (IsActionableModuleName(moduleName)) {
          ++moduleHits[moduleName];
        }
        break;
      }
      case skydiag::EventType::kModuleUnload: {
        ++summary.recent_module_unloads;
        const auto moduleName = DecodePackedShortText(event.b, event.c, event.d, /*isUtf8=*/true);
        if (IsActionableModuleName(moduleName)) {
          ++moduleHits[moduleName];
        }
        break;
      }
      case skydiag::EventType::kThreadCreate:
        ++summary.recent_thread_creates;
        break;
      case skydiag::EventType::kThreadExit:
        ++summary.recent_thread_exits;
        break;
      default:
        break;
    }
  }

  summary.module_churn_score = summary.recent_module_loads + summary.recent_module_unloads;
  summary.thread_churn_score = summary.recent_thread_creates + summary.recent_thread_exits;
  if (!moduleHits.empty() && loadingContext) {
    ++summary.module_churn_score;
  }

  std::vector<std::pair<std::wstring, std::uint32_t>> rankedModules(moduleHits.begin(), moduleHits.end());
  std::sort(rankedModules.begin(), rankedModules.end(), [](const auto& lhs, const auto& rhs) {
    if (lhs.second != rhs.second) {
      return lhs.second > rhs.second;
    }
    return lhs.first < rhs.first;
  });
  for (const auto& [moduleName, _] : rankedModules) {
    summary.recent_non_system_modules.push_back(moduleName);
    if (summary.recent_non_system_modules.size() >= 4u) {
      break;
    }
  }

  // Quiet play writes no events, so the newest one can be long before the
  // freeze. The main thread's last heartbeat is when it stopped.
  AddGameStateContext(events, captureMs.value_or(std::max(maxMs, lastHeartbeatMs)), summary);

  summary.has_context =
    summary.recent_module_loads > 0u ||
    summary.recent_module_unloads > 0u ||
    summary.recent_thread_creates > 0u ||
    summary.recent_thread_exits > 0u;
  return summary;
}

}  // namespace skydiag::dump_tool::internal
