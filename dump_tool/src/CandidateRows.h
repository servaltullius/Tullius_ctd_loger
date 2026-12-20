#pragma once

#include <nlohmann/json_fwd.hpp>

namespace skydiag::dump_tool {

// Indices into the finished Summary's arrays, before the viewer localizes
// each row. The order is also used to grade predictions (ADR-0047).
nlohmann::json BuildCandidateRows(const nlohmann::json& summary);

}  // namespace skydiag::dump_tool
