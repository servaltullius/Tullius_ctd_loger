#include "SkyrimDiagHelper/HangDetect.h"

#include <algorithm>

#include "SkyrimDiagHelper/Config.h"
#include "SkyrimDiagShared.h"

namespace skydiag::helper {

HangDecision EvaluateHang(
  std::uint64_t nowQpc,
  std::uint64_t lastHeartbeatQpc,
  std::uint64_t qpcFreq,
  std::uint32_t stateFlags,
  std::uint32_t thresholdInGameSec,
  std::uint32_t thresholdLoadingSec)
{
  HangDecision d{};

  if (qpcFreq == 0) {
    return d;
  }

  d.isLoading = (stateFlags & skydiag::kState_Loading) != 0u;
  d.thresholdSec = d.isLoading ? thresholdLoadingSec : thresholdInGameSec;

  if (nowQpc >= lastHeartbeatQpc) {
    const auto delta = nowQpc - lastHeartbeatQpc;
    d.secondsSinceHeartbeat = static_cast<double>(delta) / static_cast<double>(qpcFreq);
  }
  if (lastHeartbeatQpc != 0u) {
    d.evaluatedAtQpcSec = static_cast<double>(nowQpc) / static_cast<double>(qpcFreq);
  }

  d.isHang = d.thresholdSec > 0 && d.secondsSinceHeartbeat >= static_cast<double>(d.thresholdSec);
  return d;
}

HangThresholds ComputeHangThresholds(
  const HelperConfig& cfg,
  std::uint32_t stateFlags,
  bool haveLoadingSamples,
  std::uint32_t adaptiveLoadingThresholdSec)
{
  HangThresholds t{};
  t.inGameSec = (stateFlags & skydiag::kState_InMenu) != 0u
    ? std::max(cfg.hangThresholdInGameSec, cfg.hangThresholdInMenuSec)
    : cfg.hangThresholdInGameSec;
  t.loadingSec = (cfg.enableAdaptiveLoadingThreshold && haveLoadingSamples)
    ? adaptiveLoadingThresholdSec
    : cfg.hangThresholdLoadingSec;
  return t;
}

HangHeartbeatEvaluation EvaluateHangHeartbeat(
  const HelperConfig& cfg,
  const skydiag::SharedHeader& header,
  std::uint64_t nowQpc,
  std::uint32_t stateFlags,
  bool haveLoadingSamples,
  std::uint32_t adaptiveLoadingThresholdSec) noexcept
{
  const auto thresholds = ComputeHangThresholds(cfg, stateFlags, haveLoadingSamples, adaptiveLoadingThresholdSec);
  const auto heartbeatQpc = header.last_heartbeat_qpc;
  const auto decision = EvaluateHang(
    nowQpc, heartbeatQpc, header.qpc_freq, stateFlags, thresholds.inGameSec, thresholds.loadingSec);
  return { decision, heartbeatQpc };
}

}  // namespace skydiag::helper

