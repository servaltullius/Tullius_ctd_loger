#include <cassert>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iterator>
#include <string>

#include "AnalyzerInternals.h"
#include "SkyrimDiag/Blackbox.h"
#include "SkyrimDiag/SharedMemory.h"
#include "SkyrimDiagHash.h"

namespace skydiag::plugin {

SharedLayout* GetShared() noexcept
{
  static SharedLayout shared{};
  return &shared;
}

}  // namespace skydiag::plugin

namespace {

using skydiag::EventType;
using skydiag::dump_tool::WideToUtf8;
using skydiag::dump_tool::internal::FormatEventDetail;

void TestModuleLifecycleText()
{
  auto* shared = skydiag::plugin::GetShared();
  shared->header.capacity = static_cast<std::uint32_t>(std::size(shared->events));
  const std::wstring shortName = L"한글패치.dll";
  const std::wstring longPrefix = L"123456789012345678901";
  const std::wstring longName = longPrefix + L"한" + std::wstring(25, L'글') + L".dll";
  const std::wstring fitsExactly = L"12345678901234567890한";
  const auto check = [&](EventType kind, const std::wstring& name, const std::wstring& expected) {
    const auto utf8 = WideToUtf8(name);
    const auto index = shared->header.write_index;
    skydiag::plugin::PushModuleLifecycleEvent(kind, utf8);
    assert(shared->header.write_index == index + 1u);
    const auto& event = shared->events[index];
    const auto& payload = event.payload;
    assert(event.type == static_cast<std::uint16_t>(kind) && event.size == sizeof(payload));
    assert(payload.a == skydiag::hash::Fnv1a64LowerAscii(std::string_view(utf8).substr(0, 63)));
    assert(FormatEventDetail(event.type, payload.a, payload.b, payload.c, payload.d) == expected);
  };
  check(EventType::kModuleLoad, shortName, shortName);
  check(EventType::kModuleUnload, longName, longPrefix);
  check(EventType::kModuleLoad, fitsExactly + L".dll", fitsExactly);
}

void TestLegacyPartialUtf8()
{
  const std::wstring prefix(7, L'한');
  const auto utf8 = WideToUtf8(prefix + L"글");
  char bytes[24]{};
  // The old writer copied exactly 23 bytes, including two bytes of the last letter.
  std::memcpy(bytes, utf8.data(), sizeof(bytes) - 1u);
  skydiag::EventPayload payload{};
  std::memcpy(&payload.b, bytes, sizeof(payload.b));
  std::memcpy(&payload.c, bytes + sizeof(payload.b), sizeof(payload.c));
  std::memcpy(&payload.d, bytes + sizeof(payload.b) + sizeof(payload.c), sizeof(payload.d));
  const auto type = static_cast<std::uint16_t>(EventType::kModuleLoad);
  assert(FormatEventDetail(type, 0, payload.b, payload.c, payload.d) == prefix + L"\uFFFD");
}

void TestLegacyMenuBytes()
{
  skydiag::EventPayload payload{};
  skydiag::plugin::PackShortText("Menu\xA5", payload);
  const auto type = static_cast<std::uint16_t>(EventType::kMenuClose);
  assert(FormatEventDetail(type, 0, payload.b, payload.c, payload.d) == L"Menu\u00A5");
}

}  // namespace

int main()
{
  try {
    TestModuleLifecycleText();
    TestLegacyPartialUtf8();
    TestLegacyMenuBytes();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL: %s\n", e.what());
    return 1;
  }
  return 0;
}
