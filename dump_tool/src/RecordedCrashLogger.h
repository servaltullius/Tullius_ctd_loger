#pragma once

#include <filesystem>

namespace skydiag::dump_tool {

struct AnalysisResult;
void SaveCrashLoggerEvidence(const std::filesystem::path& identityDir, const AnalysisResult& result);
bool RestoreCrashLoggerEvidence(AnalysisResult& result);

}  // namespace skydiag::dump_tool
