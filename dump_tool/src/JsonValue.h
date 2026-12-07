#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>

namespace skydiag::dump_tool {

// obj[key] as T, or `fallback` when obj is no object, the key is missing, or
// it holds another type. nlohmann's value() throws in that last case, and a
// sidecar written by another version or damaged on disk (the incident
// manifest, the plugin scan, MO2 state) must not cost the whole analysis or
// output over one field.
template <class T>
T JsonValueOr(const nlohmann::json& obj, const char* key, T fallback)
{
  if (!obj.is_object()) {
    return fallback;
  }
  const auto it = obj.find(key);
  if (it == obj.end()) {
    return fallback;
  }
  try {
    return it->get<T>();
  } catch (const nlohmann::json::exception&) {
    return fallback;
  }
}

// A number the record holds as a non-negative integer; nothing for a missing
// key, null or another type, which must not match a zero address or thread.
inline std::optional<std::uint64_t> JsonUnsigned(const nlohmann::json& obj, const char* key, bool allowSigned = false)
{
  if (!obj.is_object()) {
    return std::nullopt;
  }
  const auto it = obj.find(key);
  if (it == obj.end()) {
    return std::nullopt;
  }
  if (it->is_number_unsigned()) {
    return it->get<std::uint64_t>();
  }
  if (allowSigned && it->is_number_integer() && it->get<std::int64_t>() >= 0) {
    return static_cast<std::uint64_t>(it->get<std::int64_t>());
  }
  return std::nullopt;
}

}  // namespace skydiag::dump_tool
