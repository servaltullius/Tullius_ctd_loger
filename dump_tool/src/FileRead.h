#pragma once

#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool {

inline bool ReadTextFileUtf8(const std::filesystem::path& path, std::string* out)
{
  if (out) {
    out->clear();
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (out) {
    *out = ss.str();
  }
  return true;
}

inline std::optional<nlohmann::json> ReadJsonFile(
  const std::filesystem::path& path, bool allowExceptions)
{
  std::ifstream file(path);
  if (!file.is_open()) {
    return std::nullopt;
  }
  return nlohmann::json::parse(file, nullptr, allowExceptions);
}

}  // namespace skydiag::dump_tool
