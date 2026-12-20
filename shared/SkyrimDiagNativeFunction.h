#pragma once

// The names a plugin registered a Papyrus native function under: the function
// and the script that declares it. They are the names scripts use, and they
// do not depend on the plugin's symbols.
//
// Shared by the helper and the analyzer, as SkyrimDiagRtti.h is: the helper
// runs it over the live game for every native function object it finds, and
// adds every range read to the dump; the analyzer runs it over the dump. The
// reader is all-or-nothing: bool read(std::uint64_t address, void* destination, std::size_t size).
//
// Layout (NativeFunctionBase in CommonLibSSE-NG, NativeFunction in SKSE64,
// SE/AE): BSFixedString name at 0x10 and objName at 0x18. A BSFixedString is
// a pointer to the characters.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "SkyrimDiagRtti.h"

namespace skydiag::native_function {

// "NativeFunction<...>" (CommonLib) and "NativeFunction2<...>" (SKSE64).
inline constexpr std::string_view kTypeNamePrefix = ".?AV?$NativeFunction";
inline constexpr std::uint64_t kNameOffset = 0x10;
inline constexpr std::uint64_t kScriptOffset = 0x18;
inline constexpr std::size_t kMaxNameBytes = 128;

struct Names
{
  std::string function;  // "ResetVariant"
  std::string script;    // "DynamicArmor"
};

inline bool IsNativeFunction(const rtti::ObjectInfo& object)
{
  return object.type_name.rfind(kTypeNamePrefix, 0) == 0;
}

// Both names, or nothing: one that is not a Papyrus identifier means that the
// object does not have the layout above.
template <class Reader>
std::optional<Names> ReadNames(const Reader& read, std::uint64_t object)
{
  const auto identifier = [&read](std::uint64_t slot, std::string& out) {
    std::uint64_t characters = 0;
    if (!rtti::detail::ReadValue(read, slot, characters) || !rtti::detail::PlausiblePointer(characters) ||
        !rtti::detail::ReadCString(read, characters, kMaxNameBytes, /*asciiOnly=*/true, out)) {
      return false;
    }
    for (const char c : out) {
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
        return false;
      }
    }
    return true;
  };
  Names names{};
  if (!identifier(object + kNameOffset, names.function) || !identifier(object + kScriptOffset, names.script)) {
    return std::nullopt;
  }
  return names;
}

}  // namespace skydiag::native_function
