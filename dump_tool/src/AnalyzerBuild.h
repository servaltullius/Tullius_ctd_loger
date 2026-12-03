#pragma once

namespace skydiag::dump_tool {

// Identifies the analyzer's code and data (scripts/write_analyzer_build.py).
// Builds of one product version, such as two RCs, differ in it when their
// results can differ (ADR-0020).
const char* AnalyzerBuild() noexcept;

}  // namespace skydiag::dump_tool
