#include "SkyrimDiagHelper/HeadlessAnalysisPolicy.h"

#include "SkyrimDiagHelper/Config.h"

#include <cassert>

using skydiag::helper::HelperConfig;
using skydiag::helper::ShouldRunHeadlessDumpAnalysis;

static void Test_AutomaticReportsUseOneWriter()
{
  HelperConfig cfg{};
  for (const bool viewer : { false, true }) {
    cfg.autoOpenViewerOnCrash = cfg.autoOpenViewerOnHang = cfg.autoOpenViewerOnManualCapture = viewer;
    cfg.autoAnalyzeDump = false;
    assert(!ShouldRunHeadlessDumpAnalysis(cfg, false));
    assert(!ShouldRunHeadlessDumpAnalysis(cfg, true));
    cfg.autoAnalyzeDump = true;
    assert(ShouldRunHeadlessDumpAnalysis(cfg, false));
    assert(!ShouldRunHeadlessDumpAnalysis(cfg, true));
  }
}

static void Test_Wine_DisablesViewerAutoOpenSoCapturesGetReports()
{
  HelperConfig cfg{};
  cfg.autoAnalyzeDump = true;
  cfg.autoOpenViewerOnCrash = true;
  cfg.autoOpenViewerOnHang = true;
  cfg.autoOpenViewerOnManualCapture = true;
  assert(skydiag::helper::ApplyWineViewerPolicy(&cfg, /*runningUnderWine=*/true));
  assert(!cfg.autoOpenViewerOnCrash);
  assert(!cfg.autoOpenViewerOnHang);
  assert(!cfg.autoOpenViewerOnManualCapture);
  assert(ShouldRunHeadlessDumpAnalysis(cfg, false));

  // Already off: nothing to change.
  assert(!skydiag::helper::ApplyWineViewerPolicy(&cfg, /*runningUnderWine=*/true));
}

static void Test_Windows_And_WineOverride_KeepViewerSettings()
{
  HelperConfig windows{};
  windows.autoOpenViewerOnCrash = true;
  windows.autoOpenViewerOnHang = true;
  assert(!skydiag::helper::ApplyWineViewerPolicy(&windows, /*runningUnderWine=*/false));
  assert(windows.autoOpenViewerOnCrash && windows.autoOpenViewerOnHang);

  HelperConfig overridden{};
  overridden.autoOpenViewerOnCrash = true;
  overridden.autoOpenViewerUnderWine = true;
  assert(!skydiag::helper::ApplyWineViewerPolicy(&overridden, /*runningUnderWine=*/true));
  assert(overridden.autoOpenViewerOnCrash);

  assert(!skydiag::helper::ApplyWineViewerPolicy(nullptr, /*runningUnderWine=*/true));
}

int main()
{
  Test_Wine_DisablesViewerAutoOpenSoCapturesGetReports();
  Test_Windows_And_WineOverride_KeepViewerSettings();
  Test_AutomaticReportsUseOneWriter();
  return 0;
}

