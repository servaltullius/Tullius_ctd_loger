#include "AddressResolver.h"
#include "FileRead.h"

#include <utility>

#include <nlohmann/json.hpp>

namespace skydiag::dump_tool {

bool AddressResolver::LoadFromJson(
  const std::filesystem::path& jsonPath,
  const std::string& gameVersion,
  LoadStatus* outStatus)
{
  if (outStatus) {
    *outStatus = LoadStatus::kInvalidJson;
  }
  m_functions.clear();

  try {
    const auto document = ReadJsonFile(jsonPath, /*allowExceptions=*/true);
    if (!document) {
      if (outStatus) {
        *outStatus = LoadStatus::kFileOpenFailed;
      }
      return false;
    }
    const auto& j = *document;
    if (!j.is_object() || !j.contains("game_versions") || !j["game_versions"].is_object()) {
      if (outStatus) {
        *outStatus = LoadStatus::kInvalidJson;
      }
      return false;
    }
    const auto& versions = j["game_versions"];
    if (!versions.contains(gameVersion) || !versions[gameVersion].is_object()) {
      if (outStatus) {
        *outStatus = LoadStatus::kMissingGameVersion;
      }
      return false;
    }

    const auto& raw = versions[gameVersion];
    const auto* entries = &raw;
    if (raw.contains("functions") && raw["functions"].is_object()) {
      entries = &raw["functions"];
    }

    std::unordered_map<std::uint64_t, std::string> loaded;
    for (const auto& [offsetStr, name] : entries->items()) {
      if (!name.is_string()) {
        continue;
      }
      try {
        const std::uint64_t offset = std::stoull(offsetStr, nullptr, 16);
        loaded[offset] = name.get<std::string>();
      } catch (...) {
        continue;
      }
    }
    if (loaded.empty()) {
      if (outStatus) {
        *outStatus = LoadStatus::kEmptyEntries;
      }
      return false;
    }
    m_functions = std::move(loaded);
    if (outStatus) {
      *outStatus = LoadStatus::kOk;
    }
    return true;
  } catch (...) {
    if (outStatus) {
      *outStatus = LoadStatus::kInvalidJson;
    }
    return false;
  }
}

std::optional<std::string> AddressResolver::Resolve(std::uint64_t functionStart) const
{
  // Exact match only: the caller passes the start of the .pdata function
  // that contains a frame. Naming an address after the nearest known
  // function below it would name the wrong function whenever the table
  // lacks the real one.
  const auto it = m_functions.find(functionStart);
  if (it != m_functions.end()) {
    return it->second;
  }
  return std::nullopt;
}

}  // namespace skydiag::dump_tool
