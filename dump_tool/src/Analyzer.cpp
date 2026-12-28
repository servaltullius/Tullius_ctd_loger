#include "Analyzer.h"
#include "AnalyzerPipeline.h"
#include "AnalyzerScoringPolicy.h"
#include "AddressResolver.h"
#include "Bucket.h"
#include "CandidateConsensus.h"
#include "EvidenceBuilder.h"
#include "EvidenceBuilderPrivate.h"
#include "FreezeCandidateConsensus.h"
#include "GraphicsInjectionDiag.h"
#include "MainThreadWait.h"
#include "TroubleshootingGuide.h"
#include "CrashLogger.h"
#include "CrashLoggerParseCore.h"
#include "CleanExitEvidence.h"
#include "DumpIdentity.h"
#include "AnalyzerInternals.h"
#include "AnalyzerInternalsStackwalkPriv.h"
#include "PapyrusCall.h"
#include "ScriptEvidence.h"
#include "RecordedCrashLogger.h"
#include "MinidumpUtil.h"
#include "GpuDriverLog.h"
#include "JsonValue.h"
#include "MemorySnapshot.h"
#include "ProblematicModules.h"
#include "Mo2Index.h"
#include "SkyrimDiagLongPath.h"
#include "Utf.h"

#include <Windows.h>

#include <DbgHelp.h>

#include <algorithm>
#include <cwctype>
#include <cstddef>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "SkyrimDiagProtocol.h"
#include "SkyrimDiagShared.h"

namespace skydiag::dump_tool {

using skydiag::dump_tool::minidump::IsExternalSoftwareModule;
using skydiag::dump_tool::minidump::IsGameExeModule;
using skydiag::dump_tool::minidump::IsKnownHookFramework;
using skydiag::dump_tool::minidump::IsLikelyWindowsSystemModulePath;
using skydiag::dump_tool::minidump::IsSystemishModule;
using skydiag::dump_tool::minidump::IsSystemishModuleAt;
using skydiag::dump_tool::minidump::LoadHookFrameworksFromJson;
using skydiag::dump_tool::minidump::LoadAllModules;
using skydiag::dump_tool::minidump::MappedFile;
using skydiag::dump_tool::minidump::ModuleInfo;
using skydiag::dump_tool::minidump::ReadStreamSized;
using skydiag::dump_tool::minidump::WideLower;

namespace {

// A DLL at the lowest base address is not necessarily the process image.
// Preserve the original module-list position and require a positive .exe
// identification before excluding a dump. A SkyrimDiag stream also covers
// renamed executables and game dumps with an incomplete module list.
void IdentifyDumpTarget(const std::vector<ModuleInfo>& modules, AnalysisResult& out)
{
  bool game = out.has_blackbox || out.is_second_fault_capture;
  for (const auto& module : modules) {
    const auto lower = WideLower(module.filename);
    if (module.is_primary_image && lower.ends_with(L".exe")) out.target_image = module.filename;
    if (module.is_game_exe || lower == L"skse64.dll" || lower == L"sksevr.dll" ||
        (lower.ends_with(L".dll") && (lower.starts_with(L"skse64_") || lower.starts_with(L"sksevr_")))) {
      game = true;
    }
  }
  out.target_status = game ? "skyrim" : out.target_image.empty() ? "unknown" : "other";
  if (out.target_status == "unknown") {
    out.diagnostics.push_back(out.language == i18n::Language::kEnglish
      ? L"[Target] The main executable could not be verified. Analysis uses the available dump records."
      : L"[대상] 실행 파일을 확인할 수 없어 덤프에 남은 기록으로 분석했습니다.");
  }
}

std::string NowIso8601Utc()
{
  const std::time_t now = std::time(nullptr);
  if (now == static_cast<std::time_t>(-1)) {
    return {};
  }
  std::tm tmUtc{};
  if (gmtime_s(&tmUtc, &now) != 0) {
    return {};
  }
  char buf[32]{};
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmUtc) == 0) {
    return {};
  }
  return buf;
}


// Bounded corroboration bonuses from Crash Logger top-module ranking.
constexpr std::uint32_t kCrashLoggerBonusRank0 = 18u;  // top suspect
constexpr std::uint32_t kCrashLoggerBonusRank1 = 14u;
constexpr std::uint32_t kCrashLoggerBonusRank2 = 10u;
constexpr std::uint32_t kCrashLoggerBonusRank3to4 = 8u;
constexpr std::uint32_t kCrashLoggerBonusDeep   = 6u;  // rank > 4
constexpr std::uint32_t kCrashLoggerDirectFaultPromotion = 32u;
constexpr std::uint32_t kCrashLoggerFirstActionablePromotion = 20u;
constexpr std::uint32_t kCrashLoggerProbableStreakPromotion = 14u;
constexpr std::uint32_t kCrashLoggerCppExceptionSupport = 10u;

std::uint32_t CrashLoggerRankBonus(std::size_t rank)
{
  if (rank == 0) return kCrashLoggerBonusRank0;
  if (rank == 1) return kCrashLoggerBonusRank1;
  if (rank == 2) return kCrashLoggerBonusRank2;
  if (rank <= 4) return kCrashLoggerBonusRank3to4;
  return kCrashLoggerBonusDeep;
}

std::uint32_t ScalePromotionByDepth(std::uint32_t base, std::size_t depth)
{
  if (depth <= 2u) {
    return base;
  }
  if (depth <= 5u) {
    return (base * 3u) / 5u;
  }
  if (depth <= internal::policy::kMaxActionableFrameDepth) {
    return std::max<std::uint32_t>(base / 5u, 4u);
  }
  return 0u;
}

bool CanPromoteCrashLoggerFrameModule(std::wstring_view module)
{
  if (module.empty()) {
    return false;
  }
  return !IsKnownHookFramework(module) &&
         !IsSystemishModule(module) &&
         !IsExternalSoftwareModule(module) &&
         !IsGameExeModule(module);
}

bool IsCrashLoggerFrameModuleLoadedFromSystemPath(
  std::wstring_view module,
  const std::unordered_set<std::wstring>& systemOrExternalLower)
{
  const std::wstring key = WideLower(internal::NormalizeCrashLoggerModuleFilename(module));
  return !key.empty() && systemOrExternalLower.contains(key);
}

// The paired Crash Logger log is about this crash: not an ambiguous time
// pairing, and its exception location ("KERNELBASE.dll+00C483A", possibly
// path-qualified) does not contradict the dump's fault. A fault inside Crash
// Logger itself is a secondary fault while it reported this crash, so the log
// still describes it. DowngradeCrashLoggerLogForOtherLocation already folds a
// contradicting location into the ambiguous flag; the check stays here so the
// gate holds on its own.
bool CrashLoggerLogDescribesThisCrash(const AnalysisResult& out)
{
  return !out.crash_logger_log_path.empty() && !out.crash_logger_pairing_ambiguous &&
         !crashlogger_core::CrashLoggerLocationContradictsDumpFault(
           out.crash_logger_exception_location,
           out.fault_module_filename,
           out.fault_module_offset);
}

// The time pairing (up to 120 s apart) can pick another crash's log even with
// no competing log nearby. When the log names a different exception location
// than the dump, handle its clues like an ambiguous pairing: still shown, but
// Low, and they neither reorder suspects nor raise candidates.
void DowngradeCrashLoggerLogForOtherLocation(AnalysisResult* out)
{
  if (!out || out->crash_logger_log_path.empty() ||
      !crashlogger_core::CrashLoggerLocationContradictsDumpFault(
        out->crash_logger_exception_location,
        out->fault_module_filename,
        out->fault_module_offset)) {
    return;
  }
  out->crash_logger_location_mismatch = true;
  out->crash_logger_pairing_ambiguous = true;
  out->crash_logger_pairing_confidence = "low";
  out->diagnostics.push_back(
    L"[CrashLogger] log exception location " + out->crash_logger_exception_location +
    L" differs from the dump fault " + out->fault_module_plus_offset +
    L"; treating the pairing as ambiguous");
}

// ADR-0036 addendum: the record the helper wrote beside B's dump
// (CrashCapture.cpp), when it is about this pair: B's address and thread, and
// A's (its "a"), all present. It gives when B reached the top-level filter,
// measured from A's own crash marker on A's blackbox clock, and whether
// execution resumed after B, which the helper may record after A's incident.
void ReadSecondFaultRecord(const std::filesystem::path& recordPath, IncidentSecondFault& second, const AnalysisResult& out)
{
  // A record is a few hundred bytes.
  constexpr std::uintmax_t kMaxRecordBytes = std::uintmax_t{ 64 } * 1024u;
  std::error_code sizeEc;
  const auto size = skydiag::FileSizeForIo(recordPath, sizeEc);
  if (sizeEc || size == 0u || size > kMaxRecordBytes || out.exc_tid == 0u) {
    return;
  }
  std::wstring readErr;
  const auto text = ReadWholeFileUtf8(skydiag::PathForIo(recordPath), &readErr);
  if (!text) {
    return;
  }
  const auto record = nlohmann::json::parse(*text, nullptr, false);
  const auto first = record.is_object() ? record.find("a") : record.end();
  if (!record.is_object() || first == record.end() ||
      JsonValueOr(record, "schema", std::string{}) != "skydiag.second_fault.v1" ||
      JsonUnsigned(record, "exception_addr", /*allowSigned=*/true) != second.address ||
      JsonUnsigned(record, "faulting_tid", /*allowSigned=*/true) != std::uint64_t{ second.tid } ||
      JsonUnsigned(*first, "exception_addr", /*allowSigned=*/true) != out.exc_addr ||
      JsonUnsigned(*first, "faulting_tid", /*allowSigned=*/true) != std::uint64_t{ out.exc_tid }) {
    return;
  }
  if (JsonValueOr(record, "resumed", false)) {
    second.resumed = true;
  }

  // A's own marker: the plugin's kCrash event carries A's code and address.
  std::optional<double> firstMs;
  for (const auto& event : out.events) {
    if (event.type == static_cast<std::uint16_t>(skydiag::EventType::kCrash) && event.a == out.exc_code &&
        event.b == out.exc_addr && (event.tid == 0u || event.tid == out.exc_tid)) {
      firstMs = event.t_ms;
    }
  }
  const auto qpc = JsonUnsigned(record, "qpc", /*allowSigned=*/true);
  if (out.blackbox_qpc_freq == 0u || !firstMs || !qpc || *qpc == 0u || *qpc < out.blackbox_start_qpc) {
    return;
  }
  const double secondMs =
    1000.0 * (static_cast<double>(*qpc - out.blackbox_start_qpc) / static_cast<double>(out.blackbox_qpc_freq));
  if (secondMs >= *firstMs) {
    second.seconds_after_first = (secondMs - *firstMs) / 1000.0;
  }
}

bool CrashLoggerExceptionModuleIsMod(
  std::wstring_view location, std::uint64_t address, const std::vector<ModuleInfo>& allModules)
{
  const auto isCrashLoggerOrGraphicsDriver = [](std::wstring_view filename) {
    return internal::IsCrashLoggerModuleName(filename) || IsGraphicsDriverModule(filename);
  };
  const auto isModModule = [&](const ModuleInfo& m) {
    return !m.is_systemish && m.external_software.empty() && !m.is_game_exe && !m.is_known_hook_framework &&
           !isCrashLoggerOrGraphicsDriver(m.filename);
  };
  if (address != 0) {
    if (const auto index = minidump::FindModuleIndexForAddress(allModules, address)) {
      return isModModule(allModules[*index]);
    }
  }

  const std::size_t plus = location.rfind(L'+');
  if (plus == std::wstring_view::npos) {
    return false;
  }
  const std::wstring module = internal::NormalizeCrashLoggerModuleFilename(location.substr(0, plus));
  const std::wstring key = WideLower(module);
  bool loaded = false;
  for (const auto& m : allModules) {
    if (WideLower(m.filename) != key) {
      continue;
    }
    loaded = true;
    if (!isModModule(m)) {
      return false;
    }
  }
  return loaded || (key.ends_with(L".dll") && !IsSystemishModule(module) &&
                    !IsExternalSoftwareModule(module) && !IsKnownHookFramework(module) &&
                    !IsGameExeModule(module) && !isCrashLoggerOrGraphicsDriver(module));
}

}  // namespace

bool internal::CrashLoggerShowsLaterCrash(const AnalysisResult& r, bool nameHang)
{
  // The helper's confirmation window lasts up to about 11 seconds after writing the dump.
  constexpr std::uint64_t kMaxLaterCrashDeltaMs = 30'000;
  if (!r.is_crash_like || r.is_hang_like || r.is_manual_capture || r.is_second_fault_capture ||
      nameHang || KeepsOutOfCrashHistory(r) ||
      r.incident_capture_kind == "hang" || r.incident_capture_kind == "manual" ||
      r.incident_unhandled_exception_signal ||
      r.crash_logger_log_path.empty() || !r.crash_logger_location_mismatch ||
      r.crash_logger_pairing_nearby_competitor_count != 0 ||
      r.crash_logger_exception_type.empty() || !r.crash_logger_pairing_log_time_from_name ||
      r.crash_logger_pairing_log_before_dump || r.crash_logger_pairing_time_delta_ms > kMaxLaterCrashDeltaMs ||
      r.pid == 0 || r.pid != r.crash_logger_process_id ||
      r.exc_tid == 0 || r.crash_logger_exception_tid == 0 || r.exc_tid == r.crash_logger_exception_tid) {
    return false;
  }

  // The WCT capture metadata can classify a capture even when its thread list is missing.
  const auto wct = TryParseWctFreezeSummary(r.wct_json_utf8);
  return !wct || (!wct->suggestsHang && wct->capture_kind != "manual");
}

void IntegrateCrashLoggerFrameSignals(
  const std::vector<ModuleInfo>& allModules,
  AnalysisResult* out,
  const PreloadedCrashLoggerData* preloaded)
{
  if (!out || out->crash_logger_log_path.empty() || out->crash_logger_conflicting_reports) {
    return;
  }

  std::optional<std::string> ownedLogUtf8;
  std::string_view logView;
  if (preloaded && !preloaded->log_utf8.empty()) {
    logView = preloaded->log_utf8;
  } else {
    std::wstring readErr;
    ownedLogUtf8 = ReadWholeFileUtf8(std::filesystem::path(out->crash_logger_log_path), &readErr);
    if (!ownedLogUtf8) {
      if (!readErr.empty()) {
        out->diagnostics.push_back(L"[CrashLogger] failed to re-read log for frame signals: " + readErr);
      }
      return;
    }
    logView = *ownedLogUtf8;
  }

  std::unordered_map<std::wstring, std::wstring> ownedCanonicalByFilenameLower;
  const std::unordered_map<std::wstring, std::wstring>* canonicalMapPtr = nullptr;
  if (preloaded && !preloaded->canonical_by_lower.empty()) {
    canonicalMapPtr = &preloaded->canonical_by_lower;
  } else {
    ownedCanonicalByFilenameLower.reserve(allModules.size());
    for (const auto& module : allModules) {
      if (!module.filename.empty()) {
        ownedCanonicalByFilenameLower.emplace(WideLower(module.filename), module.filename);
      }
    }
    canonicalMapPtr = &ownedCanonicalByFilenameLower;
  }
  const auto& canonicalByFilenameLower = *canonicalMapPtr;

  std::unordered_set<std::wstring> systemOrExternalLower;
  systemOrExternalLower.reserve(allModules.size());
  for (const auto& loaded : allModules) {
    // A GPU vendor tool or overlay is no more a mod than a Windows DLL.
    if (!loaded.filename.empty() &&
        (IsLikelyWindowsSystemModulePath(loaded.path) || !loaded.external_software.empty())) {
      systemOrExternalLower.insert(WideLower(loaded.filename));
    }
  }
  // The mod the game called for a console command counts although it is a hook
  // framework (ADR-0050): it was at work itself.
  const auto commandModule = WideLower(out->console_command_module);
  const auto promotable = [&](std::wstring_view module, bool inSystemNamedMod) {
    return inSystemNamedMod ||
           ((CanPromoteCrashLoggerFrameModule(module) || (!module.empty() && WideLower(module) == commandModule)) &&
            !IsCrashLoggerFrameModuleLoadedFromSystemPath(module, systemOrExternalLower));
  };

  // An ENB/ReShade d3d11.dll or dxgi.dll outside Windows is a mod (review H4).
  std::optional<crashlogger_core::CrashLoggerFrameSignals> ownedRawSignals;
  const crashlogger_core::CrashLoggerFrameSignals* rawSignalsPtr = nullptr;
  if (preloaded && preloaded->raw_signals) {
    rawSignalsPtr = &*preloaded->raw_signals;
  } else {
    ownedRawSignals =
      crashlogger_core::ParseCrashLoggerFrameSignalsAscii(logView, CrashLoggerSystemNamedModTest(allModules));
    rawSignalsPtr = &*ownedRawSignals;
  }
  const auto& rawSignals = *rawSignalsPtr;
  if (!rawSignals.direct_fault_module.empty()) {
    out->crash_logger_direct_fault_module =
      internal::CanonicalizeCrashLoggerModule(rawSignals.direct_fault_module, canonicalByFilenameLower);
  }
  if (!rawSignals.first_actionable_probable_module.empty()) {
    out->crash_logger_first_actionable_probable_module =
      internal::CanonicalizeCrashLoggerModule(rawSignals.first_actionable_probable_module, canonicalByFilenameLower);
    out->crash_logger_first_actionable_probable_depth = rawSignals.first_actionable_probable_depth;
  }
  if (!rawSignals.probable_streak_module.empty()) {
    out->crash_logger_probable_streak_module =
      internal::CanonicalizeCrashLoggerModule(rawSignals.probable_streak_module, canonicalByFilenameLower);
    out->crash_logger_probable_streak_start_depth = rawSignals.probable_streak_start_depth;
  }
  out->crash_logger_probable_streak_length = rawSignals.probable_streak_length;
  // The parser knows names only, so a Windows or driver DLL outside its list
  // (nvwgf2umx.dll) or a non-promotable hook framework/passive hook reads there
  // as the first plugin frame or longest streak. Refusing it below would leave
  // no actionable frame or streak at all, so rescan the probable stack with
  // loaded-path and hook-framework knowledge.
  bool firstActionableInSystemNamedMod = rawSignals.first_actionable_probable_in_system_named_mod;
  if (!out->crash_logger_first_actionable_probable_module.empty() &&
      !promotable(out->crash_logger_first_actionable_probable_module, firstActionableInSystemNamedMod)) {
    out->crash_logger_first_actionable_probable_module.clear();
    out->crash_logger_first_actionable_probable_depth = 0u;
    for (std::size_t i = 0; i < rawSignals.probable_modules_in_order.size(); ++i) {
      const bool threadEntryHook =
        i < rawSignals.probable_frame_is_thread_entry_hook.size() && rawSignals.probable_frame_is_thread_entry_hook[i];
      const bool inSystemNamedMod =
        i < rawSignals.probable_frame_in_system_named_mod.size() && rawSignals.probable_frame_in_system_named_mod[i];
      const auto module =
        internal::CanonicalizeCrashLoggerModule(rawSignals.probable_modules_in_order[i], canonicalByFilenameLower);
      if (threadEntryHook || module.empty()) {
        continue;
      }
      const bool pluginFrame = promotable(module, inSystemNamedMod);
      if (pluginFrame) {
        out->crash_logger_first_actionable_probable_module = module;
        out->crash_logger_first_actionable_probable_depth =
          i < rawSignals.probable_frame_depths.size() ? rawSignals.probable_frame_depths[i] : i;
        firstActionableInSystemNamedMod = inSystemNamedMod;
        break;
      }
    }
  }
  bool probableStreakInSystemNamedMod = rawSignals.probable_streak_in_system_named_mod;
  if ((!out->crash_logger_probable_streak_module.empty() &&
      !promotable(out->crash_logger_probable_streak_module, probableStreakInSystemNamedMod)) ||
      (!out->crash_logger_probable_streak_module.empty() &&
       out->crash_logger_probable_streak_start_depth > internal::policy::kMaxActionableFrameDepth)) {
    out->crash_logger_probable_streak_module.clear();
    out->crash_logger_probable_streak_length = 0u;
    out->crash_logger_probable_streak_start_depth = 0u;
    probableStreakInSystemNamedMod = false;
    std::wstring currentLower;
    std::wstring currentModule;
    bool currentInSystemNamedMod = false;
    std::uint32_t currentLength = 0u;
    std::size_t currentStartDepth = 0u;
    std::size_t prevDepth = 0u;
    bool hasPrevDepth = false;
    for (std::size_t i = 0; i < rawSignals.probable_modules_in_order.size(); ++i) {
      const bool threadEntryHook =
        i < rawSignals.probable_frame_is_thread_entry_hook.size() && rawSignals.probable_frame_is_thread_entry_hook[i];
      const bool inSystemNamedMod =
        i < rawSignals.probable_frame_in_system_named_mod.size() && rawSignals.probable_frame_in_system_named_mod[i];
      const auto module =
        internal::CanonicalizeCrashLoggerModule(rawSignals.probable_modules_in_order[i], canonicalByFilenameLower);
      const std::size_t frameDepth =
        i < rawSignals.probable_frame_depths.size() ? rawSignals.probable_frame_depths[i] : i;
      const bool promotableFrame = !threadEntryHook && !module.empty() &&
        frameDepth <= internal::policy::kMaxActionableFrameDepth &&
        promotable(module, inSystemNamedMod);
      if (!promotableFrame) {
        currentLower.clear();
        currentModule.clear();
        currentInSystemNamedMod = false;
        currentLength = 0u;
        currentStartDepth = 0u;
        hasPrevDepth = false;
        continue;
      }
      const std::wstring moduleLower = WideLower(module);
      if (moduleLower == currentLower && inSystemNamedMod == currentInSystemNamedMod &&
          hasPrevDepth && frameDepth == prevDepth + 1u) {
        currentLength++;
      } else {
        currentLower = moduleLower;
        currentModule = module;
        currentInSystemNamedMod = inSystemNamedMod;
        currentLength = 1u;
        currentStartDepth = frameDepth;
      }
      prevDepth = frameDepth;
      hasPrevDepth = true;
      if (currentLength > out->crash_logger_probable_streak_length) {
        out->crash_logger_probable_streak_length = currentLength;
        out->crash_logger_probable_streak_module = currentModule;
        out->crash_logger_probable_streak_start_depth = currentStartDepth;
        probableStreakInSystemNamedMod = currentInSystemNamedMod;
      }
    }
  }
  // Not from a log that may be another crash's: the stack scan drops these
  // modules from its suspects.
  if (!out->crash_logger_pairing_ambiguous) {
    for (const auto& hook : rawSignals.thread_entry_hook_modules) {
      const auto module = internal::CanonicalizeCrashLoggerModule(hook, canonicalByFilenameLower);
      if (std::find(out->thread_entry_hook_modules.begin(), out->thread_entry_hook_modules.end(), module) ==
          out->thread_entry_hook_modules.end()) {
        out->thread_entry_hook_modules.push_back(module);
      }
    }
  }

  // A frame the parser placed in a mod named like a Windows DLL is promotable
  // by that frame; the name checks below would call it a Windows DLL.
  // Frames deeper than kMaxActionableFrameDepth sit in outer dispatch / main-loop
  // hooks below the engine stack and must not be promoted as actionable leads.
  out->crash_logger_direct_fault_eligible =
    promotable(out->crash_logger_direct_fault_module, rawSignals.direct_fault_in_system_named_mod);
  out->crash_logger_first_actionable_probable_eligible =
    (out->crash_logger_first_actionable_probable_depth <= internal::policy::kMaxActionableFrameDepth) &&
    promotable(out->crash_logger_first_actionable_probable_module, firstActionableInSystemNamedMod);
  out->crash_logger_probable_streak_eligible =
    (out->crash_logger_probable_streak_length >= 2u) &&
    (out->crash_logger_probable_streak_start_depth <= internal::policy::kMaxActionableFrameDepth) &&
    promotable(out->crash_logger_probable_streak_module, probableStreakInSystemNamedMod);

  out->crash_logger_frame_signal_strength = 0;
  if (out->crash_logger_direct_fault_eligible) {
    out->crash_logger_frame_signal_strength += kCrashLoggerDirectFaultPromotion;
  }
  if (out->crash_logger_first_actionable_probable_eligible) {
    out->crash_logger_frame_signal_strength +=
      ScalePromotionByDepth(kCrashLoggerFirstActionablePromotion, out->crash_logger_first_actionable_probable_depth);
  }
  if (out->crash_logger_probable_streak_eligible) {
    out->crash_logger_frame_signal_strength +=
      ScalePromotionByDepth(kCrashLoggerProbableStreakPromotion, out->crash_logger_probable_streak_start_depth);
  }
}

// The two stacks are observations of one event. A matching prefix may
// supply a missing symbol, never a second vote or a different call order.
void MatchCrashLoggerFrames(
  const PreloadedCrashLoggerData& log, const std::vector<ModuleInfo>& modules,
  const std::optional<Mo2Index>& index, Mo2FolderCache& cache, AnalysisResult& out)
{
  if (!log.raw_signals || !CrashLoggerLogDescribesThisCrash(out) ||
      out.crash_logger_pairing_confidence != "high" || out.crash_logger_conflicting_reports ||
      out.crash_logger_process_mismatch || out.crash_logger_location_mismatch ||
      out.crash_logger_later_crash || out.crash_logger_is_thread_dump ||
      out.is_second_fault_capture || out.second_fault_lead || out.earlier_exception.detected ||
      !out.pid || out.pid != out.crash_logger_process_id || !out.exc_tid ||
      out.exc_tid != out.crash_logger_exception_tid || out.exc_tid != out.stackwalk_primary_tid ||
      !out.exc_addr || out.exc_addr != out.crash_logger_exception_address ||
      out.stackwalk_primary_pcs.empty() || out.exc_addr != out.stackwalk_primary_pcs.front()) return;

  const auto& frames = log.raw_signals->probable_frames;
  const auto count = (std::min)({ frames.size(), out.stackwalk_primary_pcs.size(), out.stackwalk_primary_modules.size() });
  for (std::size_t i = 0; i < count; ++i) {
    const auto& frame = frames[i];
    const auto name = WideLower(out.stackwalk_primary_modules[i]);
    if (!frame.address || name.empty() || frame.module.empty()) break;
    if (frame.address != out.stackwalk_primary_pcs[i] || name != WideLower(Utf8ToWide(frame.module))) {
      out.early_frame_conflict = i < 2;
      break;
    }
    out.matched_frame_functions.push_back(WideLower(Utf8ToWide(frame.function)));
  }
  if (out.matched_frame_functions.size() < 2) {
    out.matched_frame_functions.clear();
    return;
  }
  for (const auto& asset : crashlogger_core::ParseRegisterAssetsAscii(log.log_utf8)) {
    auto& row = out.register_resources.emplace_back();
    row.location = asset.location;
    row.path = Utf8ToWide(asset.path);
    if (index && !row.path.empty()) row.providers = FindMo2ProvidersForDataPath(*index, row.path, 8, &cache);
  }
}

void CollectMatchedBuilds(const std::vector<ModuleInfo>& modules, AnalysisResult& out)
{
  if (out.matched_frame_functions.empty()) return;
  // Only compare inventories for verified pairs. Once verified, include
  // SKSE plugins beyond the recovered stack, too.
  for (const auto& module : modules) {
    const auto name = WideLower(module.filename);
    if (!name.ends_with(L".dll") || !WideLower(module.path).ends_with(L"\\skse\\plugins\\" + name)) continue;
    out.captured_plugin_dlls.push_back(WideToUtf8(name));
    if (out.captured_plugin_dlls.size() > 1024) {
      out.captured_plugin_dlls.clear();
      break;
    }
  }
  std::ranges::sort(out.captured_plugin_dlls);
  for (std::size_t i = 0; i < out.matched_frame_functions.size(); ++i) {
    const auto slot = minidump::FindModuleIndexForAddress(modules, out.stackwalk_primary_pcs[i]);
    if (!slot) continue;
    const auto& module = modules[*slot];
    if (module.is_systemish || module.is_game_exe || module.is_known_hook_framework ||
        !module.time_date_stamp || module.end <= module.base) continue;
    const auto name = WideToUtf8(WideLower(module.filename));
    if (!name.ends_with(".dll") || name.size() > 255 ||
        std::ranges::any_of(out.matched_module_builds, [&](const auto& old) { return old.filename == name; })) continue;
    out.matched_module_builds.push_back({ name, module.time_date_stamp, module.end - module.base });
  }
}

struct CrashLoggerFramePromotion
{
  std::uint32_t directFaultPromotion = 0;
  std::uint32_t firstActionablePromotion = 0;
  std::uint32_t probableStreakPromotion = 0;
  std::uint32_t cppExceptionSupport = 0;
  std::uint32_t topModuleRankBonus = 0;
  std::uint32_t frameSignalStrength = 0;
  std::uint32_t totalPromotion = 0;
};

void ApplyCrashLoggerCorroborationToSuspects(
  AnalysisResult* out,
  const std::vector<ModuleInfo>& allModules)
{
  if (!out || out->suspects.empty() ||
      (out->crash_logger_top_modules.empty() &&
       out->crash_logger_frame_signal_strength == 0 &&
       out->crash_logger_cpp_exception_module.empty())) {
    return;
  }
  if (out->crash_logger_pairing_ambiguous) {
    // Keep the parsed log visible as a low-confidence clue, but do not let an
    // ambiguous time pairing reorder independently derived stack suspects.
    return;
  }

  std::unordered_map<std::wstring, std::size_t> rankByModule;
  rankByModule.reserve(out->crash_logger_top_modules.size());
  for (std::size_t i = 0; i < out->crash_logger_top_modules.size(); ++i) {
    const auto key = WideLower(out->crash_logger_top_modules[i]);
    if (key.empty()) {
      continue;
    }
    if (rankByModule.find(key) == rankByModule.end()) {
      rankByModule.emplace(key, i);
    }
  }
  const bool directFaultEligible = out->crash_logger_direct_fault_eligible;
  const bool firstActionableEligible = out->crash_logger_first_actionable_probable_eligible;
  const bool probableStreakEligible = out->crash_logger_probable_streak_eligible;
  const std::wstring directFaultLower =
    directFaultEligible ? WideLower(out->crash_logger_direct_fault_module) : std::wstring{};
  const std::wstring firstActionableLower =
    firstActionableEligible ? WideLower(out->crash_logger_first_actionable_probable_module) : std::wstring{};
  const std::wstring probableStreakLower =
    probableStreakEligible ? WideLower(out->crash_logger_probable_streak_module) : std::wstring{};
  const std::wstring cppModuleLower = WideLower(out->crash_logger_cpp_exception_module);

  struct Ranked
  {
    std::size_t index = 0;
    std::uint32_t score = 0;
    CrashLoggerFramePromotion promotion;
    std::uint32_t effective = 0;
    bool matchedCppModule = false;
    std::optional<std::size_t> matchedRank;
  };

  std::vector<Ranked> rows;
  rows.reserve(out->suspects.size());
  for (std::size_t i = 0; i < out->suspects.size(); ++i) {
    const auto key = WideLower(out->suspects[i].module_filename);
    std::optional<std::size_t> matchedRank;
    if (const auto it = rankByModule.find(key); it != rankByModule.end()) {
      matchedRank = it->second;
    }

    const bool directFaultMatches = directFaultEligible && (directFaultLower == key);
    const bool firstActionableMatches = firstActionableEligible && (firstActionableLower == key);
    const bool probableStreakMatches = probableStreakEligible && (probableStreakLower == key);
    const bool cppModuleMatches = !cppModuleLower.empty() && (cppModuleLower == key);
    // ADR-0039: the log records the reported exception, raised in a handler
    // of an earlier one. A module only on the handler's side gets nothing
    // from it: its frames there are the ones the stack walk set second.
    if (earlier_exception::IsHandlerOnlyModule(out->earlier_exception, out->suspects[i].module_filename)) {
      Ranked row{};
      row.index = i;
      row.score = out->suspects[i].score;
      row.effective = row.score;
      rows.push_back(std::move(row));
      continue;
    }

    CrashLoggerFramePromotion promotion{};
    promotion.directFaultPromotion = directFaultMatches ? kCrashLoggerDirectFaultPromotion : 0u;
    promotion.firstActionablePromotion = firstActionableMatches
      ? ScalePromotionByDepth(kCrashLoggerFirstActionablePromotion, out->crash_logger_first_actionable_probable_depth)
      : 0u;
    promotion.probableStreakPromotion = probableStreakMatches
      ? ScalePromotionByDepth(kCrashLoggerProbableStreakPromotion, out->crash_logger_probable_streak_start_depth)
      : 0u;
    promotion.cppExceptionSupport = cppModuleMatches ? kCrashLoggerCppExceptionSupport : 0u;
    promotion.topModuleRankBonus = matchedRank ? CrashLoggerRankBonus(*matchedRank) : 0u;
    promotion.frameSignalStrength = promotion.directFaultPromotion +
                                    promotion.firstActionablePromotion +
                                    promotion.probableStreakPromotion;
    promotion.totalPromotion = promotion.frameSignalStrength + promotion.cppExceptionSupport + promotion.topModuleRankBonus;

    Ranked row{};
    row.index = i;
    row.score = out->suspects[i].score;
    row.promotion = promotion;
    row.effective = row.score + row.promotion.totalPromotion;
    row.matchedCppModule = cppModuleMatches;
    row.matchedRank = matchedRank;
    rows.push_back(std::move(row));
  }

  std::stable_sort(rows.begin(), rows.end(), [&](const Ranked& a, const Ranked& b) {
    if (a.effective != b.effective) {
      return a.effective > b.effective;
    }
    if (a.promotion.frameSignalStrength != b.promotion.frameSignalStrength) {
      return a.promotion.frameSignalStrength > b.promotion.frameSignalStrength;
    }
    if (a.promotion.totalPromotion != b.promotion.totalPromotion) {
      return a.promotion.totalPromotion > b.promotion.totalPromotion;
    }
    if (a.score != b.score) {
      return a.score > b.score;
    }
    return a.index < b.index;
  });

  // The stack walk and the stack scan put a mod ahead of a hook framework
  // that scored higher (the framework is the victim more often than the
  // cause), by position only: the scores stay. Sorting by score here put the
  // framework back on top whenever a log was paired. A hook framework gets no
  // frame signal from the log (CanPromoteCrashLoggerFrameModule), so unless
  // the log itself raised another suspect above both, their order stands.
  if (!rows.empty() && rows.front().index != 0u &&
      !internal::SeenAsHookFramework(*out, out->suspects[0].module_filename) &&
      internal::SeenAsHookFramework(*out, out->suspects[rows.front().index].module_filename) &&
      rows.front().promotion.frameSignalStrength == 0u && rows.front().promotion.cppExceptionSupport == 0u) {
    const auto original = std::find_if(rows.begin(), rows.end(), [](const Ranked& r) { return r.index == 0u; });
    if (original != rows.end()) {
      std::rotate(rows.begin(), original, original + 1);
    }
  }

  std::vector<SuspectItem> reordered;
  reordered.reserve(out->suspects.size());
  const bool en = (out->language == i18n::Language::kEnglish);
  for (const auto& r : rows) {
    auto item = out->suspects[r.index];
    if (r.promotion.totalPromotion > 0) {
      item.reason += en
        ? (L" (Crash Logger frame promotion=+" + std::to_wstring(r.promotion.totalPromotion) + L")")
        : (L" (Crash Logger 프레임 가산=+" + std::to_wstring(r.promotion.totalPromotion) + L")");
      if (r.promotion.directFaultPromotion > 0) {
        item.reason += en ? L" (direct fault match)" : L" (DLL 안에서 바로 난 예외와 일치)";
      }
      if (r.promotion.firstActionablePromotion > 0) {
        item.reason += en ? L" (first actionable probable frame match)" : L" (첫 번째 유력 DLL 프레임과 일치)";
      }
      if (r.promotion.probableStreakPromotion > 0) {
        item.reason += en ? L" (probable frame streak match)" : L" (유력 DLL 프레임 연속과 일치)";
      }
      if (r.matchedCppModule) {
        item.reason += en ? L" (Crash Logger C++ exception module support)"
                          : L" (Crash Logger C++ 예외 모듈 보강)";
      }
      if (r.promotion.topModuleRankBonus > 0 && r.matchedRank) {
        item.reason += en
          ? (L" (Crash Logger top-module rank=" + std::to_wstring(*r.matchedRank + 1u) + L")")
          : (L" (Crash Logger 상위 모듈 순위=" + std::to_wstring(*r.matchedRank + 1u) + L")");
      }
    }
    reordered.push_back(std::move(item));
  }

  out->suspects = std::move(reordered);

  if (!out->suspects.empty() && !rows.empty()) {
    const auto& topRow = rows.front();
    // A hook framework's place among the log's top modules is where it sits
    // in every stack, not support for it: the stack walk lowered its
    // confidence for that reason, and the rank alone does not raise it back.
    // Likewise, a deep caller (first_depth > 5: input/main-loop pass-through
    // hook chains) must not be upgraded from Low to Medium by top-module rank
    // or a weak deep probable frame signal alone.
    const bool topIsHookFramework = internal::SeenAsHookFramework(*out, out->suspects[0].module_filename);
    const bool topIsDeepCaller =
      out->suspects[0].first_depth.has_value() && *out->suspects[0].first_depth > 5u;
    const bool hasCrashLoggerSupport =
      topRow.promotion.directFaultPromotion > 0 ||
      topRow.promotion.cppExceptionSupport > 0 ||
      (!topIsDeepCaller &&
       (topRow.promotion.frameSignalStrength > 0 ||
        (!topIsHookFramework && topRow.matchedRank && *topRow.matchedRank <= 1u)));
    out->suspects[0].confidence_level = internal::policy::ConfidenceAfterCrashLoggerCorroboration(
      out->suspects[0].confidence_level,
      hasCrashLoggerSupport,
      out->suspects_from_stackwalk);
    out->suspects[0].confidence = i18n::ConfidenceText(out->language, out->suspects[0].confidence_level);
  }
}

void SetAsideCrashLoggerCommandFrames(AnalysisResult* out)
{
  if (!out || out->console_command_passers.empty()) {
    return;
  }
  bool setAside = false;
  const auto setAsideIfPasser = [&](bool& eligible, const std::wstring& module) {
    if (eligible && std::ranges::any_of(out->console_command_passers, [&](const std::wstring& passer) {
          return _wcsicmp(passer.c_str(), module.c_str()) == 0;
        })) {
      eligible = false;
      setAside = true;
    }
  };
  setAsideIfPasser(
    out->crash_logger_first_actionable_probable_eligible, out->crash_logger_first_actionable_probable_module);
  setAsideIfPasser(out->crash_logger_probable_streak_eligible, out->crash_logger_probable_streak_module);
  if (setAside) {
    out->diagnostics.push_back(
      L"[CrashLogger] frame signals below a console command's function are not used: those plugins handed the "
      L"command on (ADR-0050)");
  }
}

void SetAsideCrashLoggerHandlerFrames(AnalysisResult* out)
{
  if (!out || !out->earlier_exception.detected) {
    return;
  }
  const auto& earlier = out->earlier_exception;
  bool setAside = false;
  const auto setAsideIfHandlerOnly = [&](bool& eligible, const std::wstring& module) {
    if (eligible && earlier_exception::IsHandlerOnlyModule(earlier, module)) {
      eligible = false;
      setAside = true;
    }
  };
  setAsideIfHandlerOnly(out->crash_logger_direct_fault_eligible, out->crash_logger_direct_fault_module);
  setAsideIfHandlerOnly(
    out->crash_logger_first_actionable_probable_eligible, out->crash_logger_first_actionable_probable_module);
  setAsideIfHandlerOnly(out->crash_logger_probable_streak_eligible, out->crash_logger_probable_streak_module);
  if (setAside) {
    out->diagnostics.push_back(
      L"[CrashLogger] frame signals in the exception handler that crashed are not used: the crash came while "
      L"handling an earlier exception (ADR-0039)");
  }
}

void CapPointerScanSuspectConfidence(AnalysisResult& out)
{
  if (out.suspects_from_stackwalk) {
    return;
  }
  // Pointer-density scans do not prove that a raw stack slot is a return
  // address. Keep their user-visible confidence Low even when Crash Logger
  // corroboration reorders the same module to the top. The blocked game
  // thread's plugin is not one of them: it comes from the walk of that
  // thread, so it keeps its Medium lead (ADR-0009, review L7).
  const bool hasBlockedLead = HasBlockedGameThread(out.main_thread_wait);
  for (auto& suspect : out.suspects) {
    if (hasBlockedLead &&
        _wcsicmp(suspect.module_filename.c_str(), out.main_thread_wait.blocked_module.c_str()) == 0) {
      continue;
    }
    suspect.confidence_level = i18n::ConfidenceLevel::kLow;
    suspect.confidence = i18n::ConfidenceText(out.language, suspect.confidence_level);
  }
}
namespace {

void DiagnoseGraphicsInjection(
  const AnalyzeOptions& opt, const std::vector<ModuleInfo>& allModules, AnalysisResult& out)
{
  // Graphics injection diagnostics (best-effort, data-driven via JSON rules).
  if (!opt.data_dir.empty()) {
    GraphicsInjectionDiag graphicsDiag;
    const auto rulesPath = std::filesystem::path(opt.data_dir) / L"graphics_injection_rules.json";
    if (!graphicsDiag.LoadRules(rulesPath)) {
      out.diagnostics.push_back(L"[Data] failed to load graphics_injection_rules.json");
    } else {
      // ENB, ReShade and DXVK are recognised by DLLs named like the Windows
      // ones they replace (d3d11.dll, dxgi.dll, dinput8.dll, d3d9.dll). The
      // game loads the Windows copies from System32 anyway, so only a copy
      // from elsewhere (the game folder) is an injector; before this, every
      // report said ENB and ReShade were detected.
      std::vector<std::wstring> moduleFilenames;
      moduleFilenames.reserve(allModules.size());
      for (const auto& m : allModules) {
        if (!m.filename.empty() && !IsLikelyWindowsSystemModulePath(m.path)) {
          moduleFilenames.push_back(m.filename);
        }
      }
      const bool faultInWindows = IsLikelyWindowsSystemModulePath(out.fault_module_path);
      out.graphics_env = graphicsDiag.DetectEnvironment(moduleFilenames);
      out.graphics_diag = graphicsDiag.Diagnose(
        moduleFilenames,
        faultInWindows ? std::wstring{} : out.fault_module_filename,
        opt.language == i18n::Language::kKorean);
    }
  }
}

void LoadGameFunctionNames(
  const AnalyzeOptions& opt, void* dumpBase, std::uint64_t dumpSize, AnalysisResult& out,
  AddressResolver& gameFunctions, bool& gameFunctionsLoaded)
{
  if (!opt.data_dir.empty() && !out.game_version.empty()) {
    const auto addrDb = std::filesystem::path(opt.data_dir) / L"address_db" / L"skyrimse_functions.json";
    AddressResolver::LoadStatus loadStatus = AddressResolver::LoadStatus::kOk;
    if (!gameFunctions.LoadFromJson(addrDb, out.game_version, &loadStatus)) {
      switch (loadStatus) {
      case AddressResolver::LoadStatus::kFileOpenFailed:
        out.diagnostics.push_back(L"[Data] address_db/skyrimse_functions.json not found");
        break;
      case AddressResolver::LoadStatus::kMissingGameVersion:
        out.diagnostics.push_back(
          L"[Data] address_db/skyrimse_functions.json has no entry for game_version " +
          Utf8ToWide(out.game_version));
        break;
      case AddressResolver::LoadStatus::kInvalidJson:
      case AddressResolver::LoadStatus::kEmptyEntries:
      default:
        out.diagnostics.push_back(L"[Data] failed to load address_db/skyrimse_functions.json");
        break;
      }
    } else {
      gameFunctionsLoaded = true;
    }
  }
  // ADR-0027: the Address Library the helper put in the dump gives game
  // frames IDs, with or without names.
  {
    void* ptr = nullptr;
    ULONG size = 0;
    if (ReadStreamSized(
          dumpBase, dumpSize, skydiag::protocol::kMinidumpUserStream_AddressLibrary, &ptr, &size) &&
        ptr && size > 0u) {
      AddressLibrary library;
      if (library.Parse(std::string_view(static_cast<const char*>(ptr), size))) {
        out.address_library_ids = library.Size();
        gameFunctions.SetAddressLibrary(std::move(library));
        gameFunctionsLoaded = true;
      } else {
        out.diagnostics.push_back(L"[Data] the dump's Address Library could not be read");
      }
    }
  }
}

void PromoteHookStubRaceLead(AnalysisResult& out)
{
  if (out.hook_stub_race.detected) {
    // ADR-0016: the dump names whose hook stub the crash ran into; the stack
    // above an address outside every module is guesswork by comparison.
    const auto& race = out.hook_stub_race;
    const bool en = out.language == i18n::Language::kEnglish;
    SuspectItem lead{};
    lead.confidence_level = i18n::ConfidenceLevel::kHigh;
    lead.confidence = i18n::ConfidenceText(out.language, lead.confidence_level);
    lead.module_filename = race.target_module;
    lead.module_path = race.target_module_path;
    lead.inferred_mod_name = race.target_mod_name;
    lead.score = out.suspects.empty() ? 1u : out.suspects.front().score + 1u;
    lead.reason = en
      ? L"The crash ran the unfinished hook stub that now jumps into this plugin"
      : L"크래시가 아직 다 써지지 않은 이 플러그인의 후킹 점프 코드를 실행함";
    std::erase_if(out.suspects, [&](const SuspectItem& s) {
      return _wcsicmp(s.module_filename.c_str(), race.target_module.c_str()) == 0;
    });
    // The rest came from a stack that starts outside every module.
    for (auto& suspect : out.suspects) {
      suspect.confidence_level = i18n::ConfidenceLevel::kLow;
      suspect.confidence = i18n::ConfidenceText(out.language, suspect.confidence_level);
    }
    out.suspects.insert(out.suspects.begin(), std::move(lead));
  }
}

void ClearCleanExitFindings(AnalysisResult& out)
{
  if (out.is_filtered_clean_exit) {
    out.suspects.clear();
    out.actionable_candidates.clear();
    out.crash_logger_object_refs.clear();
    out.crash_logger_unattributed_objects.clear();
    out.dump_objects.clear();
    out.freeze_thread_objects.clear();
    out.crash_logger_top_modules.clear();
    out.thread_entry_hook_modules.clear();
    out.stackwalk_truncation.clear();
    out.stackwalk_truncation_hook_page = 0;
    out.stackwalk_truncation_hook_next_jump.clear();
    out.stackwalk_truncation_hook_next_jump_distance = 0;
    out.console_command = {};
    out.console_command_frame.reset();
    out.console_command_module.clear();
    out.console_command_passers.clear();
    out.fault_unloaded_module.clear();
    out.fault_instruction = {};
    out.earlier_exception = {};
    out.hook_stub_race = {};
    out.freed_hook = {};
    out.crash_logger_object_types.clear();
    out.inferred_mod_name.clear();
    out.graphics_diag.reset();
    out.plugin_diagnostics.clear();
    out.missing_masters.clear();
    out.needs_bees = false;
  }
}

void MatchCrashSignature(
  const AnalyzeOptions& opt, const std::vector<ModuleInfo>& allModules, SharedSignatureDbCache& sharedSigDb,
  AnalysisResult& out)
{
  // Signature matching from external pattern DB.
  if (!out.is_filtered_clean_exit && !out.process_exit.detected && !opt.data_dir.empty()) {
    const SignatureDatabase* sigDb = sharedSigDb.Get(opt.data_dir);
    if (!sigDb) {
      out.diagnostics.push_back(L"[Data] failed to load crash_signatures.json");
    } else {
      SignatureMatchInput input{};
      input.exc_code = out.exc_code;
      input.game_version = out.game_version;
      input.fault_module = out.fault_module_filename;
      input.fault_offset = out.fault_module_offset;
      if (out.exc_code == 0xC0000005u && out.exc_info.size() >= 2u) {
        input.access_violation_address = out.exc_info[1];
      }
      input.fault_module_is_system = IsSystemishModuleAt(out.fault_module_filename, out.fault_module_path);
      const std::size_t leadingDisplayFrames =
        out.stackwalk_display_frames.size() > out.stackwalk_primary_frames.size()
          ? (out.stackwalk_display_frames.size() - out.stackwalk_primary_frames.size())
          : 0u;
      input.callstack_modules.reserve(
        leadingDisplayFrames +
        out.stackwalk_primary_frames.size() +
        out.crash_logger_top_modules.size() +
        out.suspects.size());
      for (std::size_t i = 0; i < leadingDisplayFrames; ++i) {
        const auto& frame = out.stackwalk_display_frames[i];
        if (!frame.empty() && frame.rfind(L"... ", 0) != 0) {
          input.callstack_modules.push_back(frame);
        }
      }
      for (const auto& frame : out.stackwalk_primary_frames) {
        if (!frame.empty()) {
          input.callstack_modules.push_back(frame);
        }
      }
      // A Crash Logger log is paired by time; only one that describes this
      // crash may feed a signature (a known root cause names a fix).
      const bool crashLoggerThisCrash = CrashLoggerLogDescribesThisCrash(out);
      if (crashLoggerThisCrash) {
        for (const auto& m : out.crash_logger_top_modules) {
          if (!m.empty()) {
            input.callstack_modules.push_back(m);
          }
        }
        input.cpp_exception_info = out.crash_logger_cpp_exception_info;
        input.object_types = out.crash_logger_object_types;
      }
      for (const auto& object : out.dump_objects) {
        if (!object.type_name.empty()) {
          input.object_types.push_back(object.type_name);
        }
      }
      for (const auto& s : out.suspects) {
        if (!s.module_filename.empty()) {
          input.callstack_modules.push_back(s.module_filename);
        }
      }
      // A signature's fix_module is told loaded or not from these, for a
      // crash as for a freeze.
      input.loaded_modules.reserve(allModules.size());
      for (const auto& m : allModules) {
        input.loaded_modules.push_back(m.filename);
      }
      out.signature_match = sigDb->Match(input, opt.language == i18n::Language::kKorean);
      // "may be a caught throw" does not fit a throw Crash Logger saw crash
      // the game (crash test, 2026-10-12).
      if (out.signature_match && out.signature_match->id == "CPP_EXCEPTION_HANDLED" &&
          IsCrashLoggerConfirmedCppException(out)) {
        out.signature_match.reset();
      }
      // Its text calls the throw a real CTD, which a forced close is not.
      if (out.signature_match && out.signature_match->id == "CPP_EXCEPTION_HANDLED" && out.forced_close.detected) {
        out.signature_match.reset();
      }
    }
  }
}

void ResolveIncidentSecondFault(
  const std::wstring& dumpPath, const std::vector<ModuleInfo>& allModules, AnalysisResult& out)
{
  if (!out.is_second_fault_capture) {
    if (out.incident_second_fault) {
      RunOptionalStep(L"second fault", out, [&] {
        auto& second = *out.incident_second_fault;
        if (const auto idx = minidump::FindModuleIndexForAddress(allModules, second.address)) {
          const auto& module = allModules[*idx];
          second.module_filename = module.filename;
          second.module_offset = second.address - module.base;
          second.module_plus_offset = minidump::ModulePlusOffsetText(module.filename, second.module_offset);
          second.inferred_mod_name = module.inferred_mod_name;
        }
        second.module_is_mod = CrashLoggerExceptionModuleIsMod({}, second.address, allModules);
        if (!second.dump_filename.empty()) {
          // Written beside A's dump; only its file name counts. Through a
          // handle on a long path, which MO2's file system needs.
          const auto name = std::filesystem::path(Utf8ToWide(second.dump_filename)).filename();
          const auto dumpDir = std::filesystem::path(dumpPath).parent_path();
          std::error_code existsEc;
          second.dump_missing = !name.empty() && !skydiag::ExistsForIo(dumpDir / name, existsEc) && !existsEc;
          second.dump_present = !name.empty() && skydiag::IsRegularFileForIo(dumpDir / name);
          if (second.dump_present) {
            auto recordName = name;
            recordName.replace_extension(L".json");
            ReadSecondFaultRecord(dumpDir / recordName, second, out);
          }
        }
        // Only a log whose location contradicts A's can be named as B's.
        // If either PID is unknown, the pairing must have no nearby competitor.
        const bool hasBothProcessIds = out.crash_logger_process_id != 0u && out.pid != 0u;
        second.crash_logger_log_is_second =
          !out.crash_logger_log_path.empty() && out.crash_logger_location_mismatch &&
          crashlogger_core::CrashLoggerLocationIs(
            out.crash_logger_exception_location, second.module_filename, second.module_offset) &&
          (out.crash_logger_exception_tid == 0u || out.crash_logger_exception_tid == second.tid) &&
          (hasBothProcessIds ? out.crash_logger_process_id == out.pid
                             : out.crash_logger_pairing_nearby_competitor_count == 0u);
      });
    }
  }
}

void ApplyTroubleshootingGuide(
  const TroubleshootingGuideDatabase& guides, bool hangLike, i18n::Language language, AnalysisResult& out)
{
  TroubleshootingMatchInput input{};
  input.exc_code = out.exc_code;
  input.signature_id = out.signature_match ? out.signature_match->id : "";
  input.is_hang = hangLike;
  input.is_loading = (out.state_flags & skydiag::kState_Loading) != 0u;
  input.is_snapshot = (out.exc_code == 0 && !hangLike);
  input.freeze_state = out.freeze_analysis.state_id;
  if (auto result = guides.Match(input, language)) {
    out.troubleshooting_title = std::move(result->title);
    out.troubleshooting_steps = std::move(result->steps);
  }
}

void AnalyzeFreezeConsensus(
  const std::wstring& dumpPath, void* dumpBase, std::uint64_t dumpSize, const std::vector<ModuleInfo>& allModules, const AnalyzeOptions& opt,
  bool keepOutOfHistory, const std::filesystem::path& historyPath, const std::string& analysisTimestamp,
  const std::shared_ptr<const internal::stackwalk_internal::MinidumpMemoryView>& sharedDumpMemory,
  SharedSignatureDbCache& sharedSigDb, const TroubleshootingGuideDatabase& guides,
  FreezeSignalInput& freezeSignals, AnalysisResult& out)
{
  freezeSignals.is_hang_like = out.is_hang_like;
  freezeSignals.is_snapshot_like = out.is_snapshot_like;
  freezeSignals.is_manual_capture = out.is_manual_capture;
  freezeSignals.loading_context = (out.state_flags & skydiag::kState_Loading) != 0u;
  freezeSignals.wct = internal::TryParseWctFreezeSummary(out.wct_json_utf8);
  if (out.blackbox_freeze_summary.has_context) {
    freezeSignals.blackbox = out.blackbox_freeze_summary;
  }
  freezeSignals.first_chance = out.first_chance_summary;
  if (out.hang_thread_module_consensus.has_consensus) {
    freezeSignals.thread_module_consensus = out.hang_thread_module_consensus;
  }
  if (out.modal_dialog_wait.detected) {
    freezeSignals.modal_dialog_wait = out.modal_dialog_wait;
  }
  if (!out.main_thread_wait.kind.empty()) {
    freezeSignals.main_thread_wait = out.main_thread_wait;
  }
  if (out.main_thread_lock_owner.tid != 0u) {
    freezeSignals.lock_owner = out.main_thread_lock_owner;
    freezeSignals.crash_logger_thread_dump_deadlock = out.crash_logger_thread_dump_deadlock;
  }
  if (out.engine_spin.loop_found) {
    freezeSignals.engine_spin = out.engine_spin;
  }
  if (out.engine_lock_deadlock.detected) {
    freezeSignals.engine_lock_deadlock = out.engine_lock_deadlock;
  }
  freezeSignals.actionable_candidates = out.actionable_candidates;
  out.freeze_analysis = BuildFreezeCandidateConsensus(freezeSignals, opt.language);
  out.freeze_analysis.first_chance_context = out.first_chance_summary;
  // A lock-owner freeze state is known only now and is bucketed by the owner,
  // so the history read under the main thread's wait key is read again and
  // the candidates it fed are rebuilt from it.
  if (internal::RekeyLockOwnerFreezeBucket(out) && !keepOutOfHistory) {
    RunOptionalStep(L"crash history", out, [&] { LoadCrashHistoryContext(historyPath, dumpPath, analysisTimestamp, out); });
    out.freeze_analysis = {};
    BuildEvidenceAndSummary(out, opt.language);
    freezeSignals.actionable_candidates = out.actionable_candidates;
    out.freeze_analysis = BuildFreezeCandidateConsensus(freezeSignals, opt.language);
    out.freeze_analysis.first_chance_context = out.first_chance_summary;
  }
  // A known freeze is matched by its freeze state, which is known only now
  // (the summary below is rebuilt with it).
  if (!out.signature_match && out.freeze_analysis.has_analysis && !out.freeze_analysis.state_id.empty() &&
      !out.is_filtered_clean_exit && !out.process_exit.detected && !opt.data_dir.empty()) {
    if (const SignatureDatabase* sigDb = sharedSigDb.Get(opt.data_dir)) {
      SignatureMatchInput input{};
      input.game_version = out.game_version;
      input.freeze_state = out.freeze_analysis.state_id;
      if (out.engine_spin.loop_found) {
        input.freeze_loop_module = out.engine_spin.rip_module;
        input.freeze_loop_offset = out.engine_spin.rip_offset;
      }
      internal::FillGameLockSignatureInput(dumpBase, dumpSize, allModules, out, input, sharedDumpMemory);
      input.loaded_modules.reserve(allModules.size());
      for (const auto& m : allModules) {
        input.loaded_modules.push_back(m.filename);
      }
      out.signature_match = sigDb->Match(input, opt.language == i18n::Language::kKorean);
    }
  }
  if (out.freeze_analysis.state_id == "crash_logger_thread_dump_deadlock") {
    // The generic freeze checklist ends in "disable recently added mods",
    // which this cause does not call for.
    out.troubleshooting_title.clear();
    out.troubleshooting_steps.clear();
  } else if (out.freeze_analysis.state_id == "engine_lock_deadlock") {
    // The initial guide was selected before the freeze verdict was available.
    ApplyTroubleshootingGuide(guides, freezeSignals.is_hang_like, opt.language, out);
  }
  if (out.freeze_analysis.has_analysis) {
    BuildEvidenceAndSummary(out, opt.language);
  }
}

}  // namespace

// ===== Main analysis orchestrator =====

bool AnalyzeDump(const std::wstring& dumpPath, const std::wstring& outDir, const AnalyzeOptions& opt, AnalysisResult& out, std::wstring* err)
{
  out = AnalysisResult{};
  out.language = opt.language;
  out.dump_path = dumpPath;
  out.out_dir = outDir;
  out.online_symbol_source_allowed = opt.allow_online_symbols;
  out.use_crash_logger = opt.use_crash_logger;
  out.path_redaction_applied = opt.redact_paths;

  const std::wstring dumpNameLower = WideLower(std::filesystem::path(dumpPath).filename().wstring());
  const bool nameCrash = (dumpNameLower.find(L"_crash_") != std::wstring::npos);
  const bool nameHang = (dumpNameLower.find(L"_hang_") != std::wstring::npos);

  // Memory-map the dump to avoid loading large FullMemory dumps into RAM.
  MappedFile mf{};
  if (!mf.Open(dumpPath, err)) {
    return false;
  }
  const std::uint64_t dumpSize = mf.size;
  void* dumpBase = mf.view;
  if (!ComputeDumpIdentity(mf.file.get(), dumpBase, dumpSize, &out.dump_identity, err)) {
    return false;
  }
  // When the dump was written (ADR-0025): a copy or a renamed file keeps it.
  if (dumpSize >= sizeof(MINIDUMP_HEADER)) {
    const auto* header = static_cast<const MINIDUMP_HEADER*>(dumpBase);
    if (header->Signature == MINIDUMP_SIGNATURE) {
      out.dump_capture_unix = header->TimeDateStamp;
    }
  }

  // Optional: allow external hook-framework list override.
  if (!opt.data_dir.empty()) {
    LoadHookFrameworksFromJson(std::filesystem::path(opt.data_dir) / L"hook_frameworks.json");
  }

  const auto allModules = LoadAllModules(dumpBase, dumpSize);
  if (!opt.game_version.empty()) {
    out.game_version = opt.game_version;
  } else {
    for (const auto& m : allModules) {
      if (m.is_game_exe && !m.version.empty()) {
        out.game_version = m.version;
        break;
      }
    }
  }

  std::vector<std::wstring> modulePaths;
  modulePaths.reserve(allModules.size());
  for (const auto& m : allModules) {
    if (!m.path.empty()) {
      modulePaths.push_back(m.path);
    }
  }
  RunOptionalStep(L"plugin scan", out, [&] { LoadPluginScanJson(dumpPath, dumpBase, dumpSize, out); });
  std::optional<Mo2Index> mo2Index;
  RunOptionalStep(L"MO2 index", out, [&] { mo2Index = BuildMo2IndexForDump(modulePaths, out); });
  out.problematic_modules = FindProblematicModules(allModules);

  // Exception info + fault module
  const auto excCtx = ParseExceptionInfo(dumpBase, dumpSize, out);
  ParseSecondFaultStream(dumpBase, dumpSize, out);
  ResolveFaultModule(dumpBase, dumpSize, allModules, out);

  DiagnoseGraphicsInjection(opt, allModules, out);

  // SkyrimDiag blackbox (optional)
  Mo2FolderCache sharedMo2FolderCache;
  ParseBlackboxStream(dumpBase, dumpSize, mo2Index, modulePaths, out, &sharedMo2FolderCache);
  if (out.pid == 0u) {
    void* miscPtr = nullptr;
    ULONG miscSize = 0;
    if (ReadStreamSized(dumpBase, dumpSize, MiscInfoStream, &miscPtr, &miscSize) && miscPtr &&
        miscSize >= sizeof(MINIDUMP_MISC_INFO)) {
      const auto* misc = static_cast<const MINIDUMP_MISC_INFO*>(miscPtr);
      if (misc->SizeOfInfo >= sizeof(MINIDUMP_MISC_INFO) && (misc->Flags1 & MINIDUMP_MISC1_PROCESS_ID) != 0u) {
        out.pid = misc->ProcessId;
      }
    }
  }
  IdentifyDumpTarget(allModules, out);
  if (!out.is_second_fault_capture && out.target_status != "other") {
    TryConsumeCleanExitEvidence(dumpPath, out);
  }
  // ADR-0022: a crash after the player asked the game to close (the quit
  // flag at any time before it, the other requests within 10 s). A
  // validated clean exit already says more (the game exited with code 0).
  if (!out.is_filtered_clean_exit && out.exc_code != 0u) {
    out.forced_close = internal::DetectForcedClose(out.events, out.second_fault_time_ms);
  }
  // ADR-0025: a save load the capture came before the end of.
  out.save_load = internal::DetectSaveLoad(out.events, out.second_fault_time_ms);
  out.save_load.attempt_key = internal::SaveLoadAttemptKey(out);

  // WCT stream (optional)
  void* wctPtr = nullptr;
  ULONG wctSize = 0;
  if (ReadStreamSized(dumpBase, dumpSize, skydiag::protocol::kMinidumpUserStream_WctJson, &wctPtr, &wctSize) && wctPtr && wctSize > 0) {
    out.has_wct = true;
    out.wct_json_utf8.assign(static_cast<const char*>(wctPtr), static_cast<std::size_t>(wctSize));
    out.display_changes = TryParseDisplayChanges(out.wct_json_utf8);
  }

  // RAM, commit and VRAM at capture time
  ReadMemorySnapshot(dumpBase, dumpSize, out.memory);
  LoadGpuDriverLog(dumpPath, dumpBase, dumpSize, out);
  if (out.has_wct) {
    // Freeze dumps taken from a PSS snapshot: the clone is charged to system
    // commit while the dump is written (ADR-0012).
    const auto wct = internal::TryParseWctFreezeSummary(out.wct_json_utf8);
    out.memory.commit_includes_snapshot_clone = wct && wct->pss_snapshot_used;
  }

  if (out.target_status == "other") {
    // Keep native exception, call stack and stream data available, but never
    // correlate an unrelated program with nearby game logs or crash history.
    RunOptionalStep(L"native stack", out, [&] {
      ComputeSuspects(dumpBase, dumpSize, allModules, excCtx, false, opt, out);
    });
    out.problematic_modules.clear();
    out.inferred_mod_name.clear();
    out.incident_snapshot.emplace();
    BuildEvidenceAndSummary(out, opt.language);
    if (err) err->clear();
    return true;
  }

  // Plugin scan + rules
  RunOptionalStep(L"plugin scan rules", out, [&] { IntegratePluginScan(dumpPath, allModules, dumpBase, dumpSize, opt, out); });

  // Hang detection
  const bool hangLike = DetermineHangLike(nameHang, out);
  PreloadedCrashLoggerData preloadedCrashLogger;
  // Crash Logger integration (best-effort)
  {
    const bool shouldSearchCrashLogger =
      opt.use_crash_logger &&
      !out.is_filtered_clean_exit &&
      ((out.exc_code != 0) || nameCrash || hangLike);
    if (shouldSearchCrashLogger) {
      RunOptionalStep(L"Crash Logger log", out, [&] {
        const auto crashLoggerSoftwareStack = excCtx
          ? InspectCrashLoggerSoftwareExceptionStack(dumpBase, dumpSize, allModules, *excCtx, out)
          : CrashLoggerSoftwareExceptionStack{};
        const bool crashLoggerThreadFault = excCtx && !crashLoggerSoftwareStack.near_exception &&
          InspectCrashLoggerThreadFault(dumpBase, dumpSize, allModules, *excCtx, out);
        std::uint64_t exceptionThreadStart = 0;
        if (crashLoggerSoftwareStack.near_exception || crashLoggerThreadFault) {
          for (const auto& [tid, start] : minidump::LoadThreadStartAddresses(dumpBase, dumpSize)) {
            if (tid == out.exc_tid) {
              exceptionThreadStart = start;
              break;
            }
          }
        }
        IntegrateCrashLoggerLog(
          dumpPath, allModules, modulePaths, mo2Index, out, &preloadedCrashLogger, &sharedMo2FolderCache,
          crashLoggerSoftwareStack.near_exception, exceptionThreadStart, crashLoggerSoftwareStack.near_stack_base,
          crashLoggerThreadFault);
        DowngradeCrashLoggerLogForOtherLocation(&out);
        out.crash_logger_exception_module_is_mod =
          CrashLoggerExceptionModuleIsMod(out.crash_logger_exception_location,
                                         out.crash_logger_exception_address, allModules);
        IntegrateCrashLoggerFrameSignals(allModules, &out, &preloadedCrashLogger);
      });
    }
  }
  if (!out.is_second_fault_capture) {
    RunOptionalStep(L"incident manifest", out, [&] { LoadIncidentCaptureProfile(dumpPath, outDir, out); });
  }
  // The manifest can be the only surviving evidence of a manual capture.
  internal::DetectSlowShutdown(hangLike, out);
  const auto traceArchives = [&](std::string_view stack = {}) {
    if (!mo2Index || (out.register_resources.empty() && out.resources.empty() &&
                      out.recent_scripts.empty() && stack.empty() && !internal::FindPapyrusNativeCall(out))) return;
    RunOptionalStep(L"MO2 archive members", out, [&] {
      std::filesystem::path gameDir;
      for (const auto& m : allModules) {
        if (m.is_game_exe && minidump::IsLocalFixedDrivePath(m.path)) {
          gameDir = std::filesystem::path(m.path).parent_path();
          break;
        }
      }
      std::vector<BsaQuery> queries;
      for (auto& row : out.register_resources) queries.push_back({row.path, row.archive_providers});
      for (auto& row : out.resources) queries.push_back({row.path, row.archive_providers});
      for (auto& row : out.recent_scripts) queries.push_back({row.path, row.archive_providers});
      TraceScriptEvidence(*mo2Index, gameDir, queries, stack, out);
    });
  };

  if (out.crash_logger_freeze_dump_exception) {
    traceArchives();
    ResolveIncidentSecondFault(dumpPath, allModules, out);
    RunOptionalStep(L"crash history update", out, [&] {
      RemoveReclassifiedCrashHistoryEntry(ResolveCrashHistoryPath(dumpPath, outDir, opt), out);
    });
    BuildEvidenceAndSummary(out, opt.language);
    if (err) {
      err->clear();
    }
    return true;
  }

  // Names of SkyrimSE.exe functions, for game frames of the stack walk
  // (best-effort).
  AddressResolver gameFunctions;
  bool gameFunctionsLoaded = false;
  LoadGameFunctionNames(opt, dumpBase, dumpSize, out, gameFunctions, gameFunctionsLoaded);

  const bool recaptureName = nameCrash &&
    (dumpNameLower.ends_with(L"_richer.dmp") || dumpNameLower.ends_with(L"_full.dmp"));
  if (out.exc_code != 0u && out.exc_tid != 0u &&
      out.incident_capture_kind != "crash_recapture" && !recaptureName) {
    if (const auto threads = minidump::ReadThreadList(dumpBase, dumpSize)) {
      out.dump_thread_count = static_cast<std::uint32_t>(threads->size());
      out.dump_missing_exception_thread =
        std::ranges::none_of(*threads, [&](const MINIDUMP_THREAD& thread) { return thread.ThreadId == out.exc_tid; });
    }
  }

  // Suspects (prefer callstack/stackwalk; fallback to stack scan)
  std::shared_ptr<const internal::stackwalk_internal::MinidumpMemoryView> sharedDumpMemory;
  SharedSignatureDbCache sharedSigDb;
  ComputeSuspects(
    dumpBase, dumpSize, allModules, excCtx, hangLike, opt, out,
    gameFunctionsLoaded ? &gameFunctions : nullptr,
    &sharedDumpMemory,
    &sharedSigDb);
  if (IsKnownHookFramework(out.console_command_module)) {
    // The log was read before the call stack showed whose command it was.
    RunOptionalStep(L"Crash Logger log", out, [&] {
      IntegrateCrashLoggerFrameSignals(allModules, &out, &preloadedCrashLogger);
    });
  }
  SetAsideCrashLoggerHandlerFrames(&out);
  SetAsideCrashLoggerCommandFrames(&out);
  ConfirmCrashLoggerFreezeDumpFault(out);
  if (out.symbol_runtime_degraded) {
    out.diagnostics.push_back(L"[Symbols] degraded runtime environment detected; stackwalk/source lookup may be limited");
  }

  if (!out.modal_dialog_wait.detected) {
    // A modal wait already explains the hang; corroborating bystander stack
    // modules with Crash Logger frames would only re-promote them.
    ApplyCrashLoggerCorroborationToSuspects(&out, allModules);
  }
  CapPointerScanSuspectConfidence(out);
  PromoteHookStubRaceLead(out);

  ClearCleanExitFindings(out);

  internal::ComputeCrashBucket(out);

  MatchCrashSignature(opt, allModules, sharedSigDb, out);

  ResolveIncidentSecondFault(dumpPath, allModules, out);

  if (!hangLike && !out.is_filtered_clean_exit && !out.crash_logger_freeze_dump_fault) {
    RunOptionalStep(L"Crash Logger frame match", out, [&] {
      MatchCrashLoggerFrames(preloadedCrashLogger, allModules, mo2Index, sharedMo2FolderCache, out);
      if (RestoreCrashLoggerEvidence(out)) {
        if (mo2Index) {
          for (auto& row : out.register_resources) {
            row.providers = FindMo2ProvidersForDataPath(*mo2Index, row.path, 8, &sharedMo2FolderCache);
          }
        }
        if (!excCtx || excCtx->Rip != out.exc_addr || (excCtx->ContextFlags & CONTEXT_INTEGER) != CONTEXT_INTEGER ||
            out.exc_code != 0xc0000005u || out.exc_info.size() < 2 || out.exc_info[0] != 0 ||
            (out.matched_null_base == "rax" && excCtx->Rax) || (out.matched_null_base == "rcx" && excCtx->Rcx)) {
          out.matched_null_base.clear();
        }
      }
      CollectMatchedBuilds(allModules, out);
      if (!out.crash_logger_recorded && !out.matched_frame_functions.empty() && excCtx && excCtx->Rip == out.exc_addr &&
          (excCtx->ContextFlags & CONTEXT_INTEGER) == CONTEXT_INTEGER &&
          out.exc_code == 0xC0000005u && out.exc_info.size() >= 2 && out.exc_info[0] == 0 &&
          out.crash_logger_exception_type == L"EXCEPTION_ACCESS_VIOLATION") {
        const auto base = crashlogger_core::NullReadBaseAscii(
          WideToUtf8(out.crash_logger_exception_instruction), out.exc_info[1]);
        if ((base == "rax" && !excCtx->Rax) || (base == "rcx" && !excCtx->Rcx)) out.matched_null_base = base;
      }
    });
  }

  std::string scriptStack;
  if (!hangLike && !out.is_filtered_clean_exit && !out.crash_logger_freeze_dump_fault &&
      excCtx && excCtx->Rip == out.exc_addr && excCtx->Rsp >= 4096 && sharedDumpMemory &&
      IsGameExeModule(out.fault_module_filename) && IsScriptOverwrite(out)) {
    std::size_t read = 0;
    scriptStack.resize(4096);
    if (!sharedDumpMemory->ReadDump(excCtx->Rsp - scriptStack.size(), scriptStack.data(), scriptStack.size(), read) ||
        read != scriptStack.size()) scriptStack.clear();
  }
  traceArchives(scriptStack);

  // Exit errors belong outside the crash history and its statistics.
  const bool keepOutOfHistory = internal::KeepsOutOfCrashHistory(out);
  // A second fault dump can read the history, but A is already there (ADR-0036).
  const bool addToCrashHistory = !keepOutOfHistory && !out.is_second_fault_capture;
  const auto analysisTimestamp = NowIso8601Utc();
  const auto historyPath = ResolveCrashHistoryPath(dumpPath, outDir, opt);
  if (!keepOutOfHistory) {
    RunOptionalStep(L"crash history", out, [&] { LoadCrashHistoryContext(historyPath, dumpPath, analysisTimestamp, out); });
  }

  // Best-effort troubleshooting guide matching. Not for a forced close: the
  // player has nothing to do (ADR-0022).
  TroubleshootingGuideDatabase guides;
  if (!keepOutOfHistory && !opt.data_dir.empty()) {
    const auto guidesPath = std::filesystem::path(opt.data_dir) / L"troubleshooting_guides.json";
    if (!guides.LoadFromJson(guidesPath)) {
      out.diagnostics.push_back(L"[Data] failed to load troubleshooting_guides.json");
    } else {
      ApplyTroubleshootingGuide(guides, hangLike, opt.language, out);
    }
  }

  BlackboxFreezeSummary blackboxFreezeSummary{};
  if (out.has_blackbox) {
    blackboxFreezeSummary = internal::BuildBlackboxFreezeSummary(
      out.events,
      (out.state_flags & skydiag::kState_Loading) != 0u,
      out.blackbox_last_heartbeat_ms,
      out.second_fault_time_ms);
  }
  out.blackbox_freeze_summary = std::move(blackboxFreezeSummary);
  out.first_chance_summary = internal::BuildFirstChanceSummary(
    out.events,
    (out.state_flags & skydiag::kState_Loading) != 0u,
    out.second_fault_time_ms);

  BuildEvidenceAndSummary(out, opt.language);
  FreezeSignalInput freezeSignals{};
  AnalyzeFreezeConsensus(
    dumpPath, dumpBase, dumpSize, allModules, opt, keepOutOfHistory, historyPath, analysisTimestamp,
    sharedDumpMemory, sharedSigDb, guides, freezeSignals, out);
  if (out.process_exit.detected || (out.crash_logger_freeze_dump_fault && keepOutOfHistory)) {
    RunOptionalStep(L"crash history update", out, [&] { RemoveReclassifiedCrashHistoryEntry(historyPath, out); });
  } else if (addToCrashHistory) {
    RunOptionalStep(L"crash history update", out, [&] { AppendCrashHistoryEntry(historyPath, dumpPath, analysisTimestamp, out); });
  }
  if (err) err->clear();
  return true;
}

}  // namespace skydiag::dump_tool
