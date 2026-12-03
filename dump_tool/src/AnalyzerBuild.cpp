#include "AnalyzerBuild.h"

// Generated at build time; only this file includes it, so a changed id
// recompiles nothing else.
#include "SkyrimDiagAnalyzerBuild.h"

namespace skydiag::dump_tool {

const char* AnalyzerBuild() noexcept
{
  return SKYDIAG_ANALYZER_BUILD;
}

}  // namespace skydiag::dump_tool
