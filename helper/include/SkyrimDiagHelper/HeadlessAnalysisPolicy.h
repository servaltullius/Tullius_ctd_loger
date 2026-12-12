#pragma once

#include "SkyrimDiagHelper/Config.h"

namespace skydiag::helper {

// Process creation (including a successful viewer launch) says nothing
// about publication. Only an existing writer for the dump suppresses a run.
inline bool ShouldRunHeadlessDumpAnalysis(const HelperConfig& cfg, bool analysisAlreadyRunning)
{
  return cfg.autoAnalyzeDump && !analysisAlreadyRunning;
}

// The WinUI viewer cannot run on Wine/Proton. The CLI can still create a report.
inline bool ApplyWineViewerPolicy(HelperConfig* cfg, bool runningUnderWine)
{
  if (!cfg || !runningUnderWine || cfg->autoOpenViewerUnderWine) {
    return false;
  }
  const bool changed =
    cfg->autoOpenViewerOnCrash || cfg->autoOpenViewerOnHang || cfg->autoOpenViewerOnManualCapture;
  cfg->autoOpenViewerOnCrash = false;
  cfg->autoOpenViewerOnHang = false;
  cfg->autoOpenViewerOnManualCapture = false;
  return changed;
}

}  // namespace skydiag::helper

