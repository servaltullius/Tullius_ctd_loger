#pragma once

#include "BsaIndex.h"

namespace skydiag::dump_tool {

struct AnalysisResult;
bool IsScriptOverwrite(const AnalysisResult& r);
void TraceScriptEvidence(const Mo2Index& index, const std::filesystem::path& game,
                         const std::vector<BsaQuery>& queries, std::string_view stack, AnalysisResult& r);

}  // namespace skydiag::dump_tool
