#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace skydiag {

// A jump stub found in executable private memory (ADR-0024): where it starts
// in the bytes, how long it is, its form, and the absolute address it jumps to.
struct HookStub
{
  std::uint32_t offset = 0;
  std::uint32_t length = 0;
  const char* kind = "";
  std::uint64_t target = 0;
};

// The jump stubs hooking code leaves in its trampoline pages:
// - "jmp_abs": FF 25 00000000 <abs64> (CommonLib REL::Trampoline, SKSE's
//   branch pool: 14 bytes)
// - "mov_rax_jmp": 48 B8 <abs64> FF E0 (mov rax, imm64; jmp rax: 12 bytes)
// - "mov_r11_jmp": 49 BB <abs64> 41 FF E3 (mov r11, imm64; jmp r11: 13 bytes)
inline std::optional<HookStub> DecodeHookStubAt(const std::uint8_t* bytes, std::size_t size) noexcept
{
  if (!bytes) {
    return std::nullopt;
  }
  const auto abs64At = [bytes](std::size_t at) noexcept {
    std::uint64_t value = 0;
    std::memcpy(&value, bytes + at, sizeof(value));
    return value;
  };
  if (size >= 14 && bytes[0] == 0xFF && bytes[1] == 0x25 && bytes[2] == 0 && bytes[3] == 0 &&
      bytes[4] == 0 && bytes[5] == 0) {
    return HookStub{ 0u, 14u, "jmp_abs", abs64At(6) };
  }
  if (size >= 12 && bytes[0] == 0x48 && bytes[1] == 0xB8 && bytes[10] == 0xFF && bytes[11] == 0xE0) {
    return HookStub{ 0u, 12u, "mov_rax_jmp", abs64At(2) };
  }
  if (size >= 13 && bytes[0] == 0x49 && bytes[1] == 0xBB && bytes[10] == 0x41 && bytes[11] == 0xFF &&
      bytes[12] == 0xE3) {
    return HookStub{ 0u, 13u, "mov_r11_jmp", abs64At(2) };
  }
  return std::nullopt;
}

// A stub to address 0 is unwritten space. At most maxStubs, in byte order.
inline std::vector<HookStub> DecodeHookStubs(const std::uint8_t* bytes, std::size_t size, std::size_t maxStubs = 128)
{
  std::vector<HookStub> stubs;
  if (!bytes) {
    return stubs;
  }
  std::size_t i = 0;
  while (i < size && stubs.size() < maxStubs) {
    auto stub = DecodeHookStubAt(bytes + i, size - i);
    if (!stub) {
      ++i;
      continue;
    }
    if (stub->target != 0u) {
      stub->offset = static_cast<std::uint32_t>(i);
      stubs.push_back(*stub);
    }
    i += stub->length;
  }
  return stubs;
}

}  // namespace skydiag
