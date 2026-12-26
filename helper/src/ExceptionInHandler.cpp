#include "ExceptionInHandler.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <vector>

#include "SkyrimDiagHandle.h"
#include "StackCodeMemory.h"

namespace skydiag::helper::internal {
namespace {

// The record follows the CONTEXT and its CONTEXT_EX (0x4F0 on Windows 10 and
// 11). It is looked for in this window, as the analyzer does (ADR-0039), so
// another layout of the extended state still finds it.
constexpr std::size_t kRecordSearchBytes = 0x400;
constexpr std::size_t kContextAlignment = 16;

template <class T>
T Load(std::span<const std::byte> bytes, std::size_t offset) noexcept
{
  T value{};
  std::memcpy(&value, bytes.data() + offset, sizeof(value));
  return value;
}

}  // namespace

DispatcherRange FindExceptionDispatcher() noexcept
{
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto entry = ntdll
    ? reinterpret_cast<std::uintptr_t>(GetProcAddress(ntdll, "KiUserExceptionDispatcher")) : std::uintptr_t{0};
  DWORD64 imageBase = 0;
  const auto* function = entry ? RtlLookupFunctionEntry(entry, &imageBase, nullptr) : nullptr;
  if (!function) {
    return {};
  }
  return {imageBase + function->BeginAddress, imageBase + function->EndAddress};
}

bool HoldsExceptionDispatch(
  std::span<const std::byte> stack,
  std::uint64_t address,
  const DispatcherRange& dispatcher,
  std::uint32_t code,
  std::uint64_t exceptionAddress) noexcept
{
  constexpr std::size_t kReturnAddressBytes = sizeof(std::uint64_t);
  constexpr std::size_t kRecordHeadBytes = offsetof(EXCEPTION_RECORD, ExceptionAddress) + sizeof(PVOID);
  const std::uint64_t firstContext =
    (address + kReturnAddressBytes + kContextAlignment - 1u) & ~std::uint64_t{kContextAlignment - 1u};
  for (std::size_t context = static_cast<std::size_t>(firstContext - address);
       context + sizeof(CONTEXT) + kRecordHeadBytes <= stack.size(); context += kContextAlignment) {
    const auto returnAddress = Load<std::uint64_t>(stack, context - kReturnAddressBytes);
    if (returnAddress <= dispatcher.begin || returnAddress > dispatcher.end) {
      continue;
    }
    const std::size_t firstRecord = context + sizeof(CONTEXT);
    const std::size_t lastRecord = std::min(firstRecord + kRecordSearchBytes, stack.size()) - kRecordHeadBytes;
    for (std::size_t record = firstRecord; record <= lastRecord; record += sizeof(PVOID)) {
      if (Load<std::uint32_t>(stack, record + offsetof(EXCEPTION_RECORD, ExceptionCode)) == code &&
          Load<std::uint64_t>(stack, record + offsetof(EXCEPTION_RECORD, ExceptionAddress)) == exceptionAddress) {
        return true;
      }
    }
  }
  return false;
}

bool IsThreadHandlingException(
  HANDLE process,
  std::uint32_t tid,
  std::uint32_t code,
  std::uint64_t exceptionAddress) noexcept
{
  static const DispatcherRange dispatcher = FindExceptionDispatcher();
  const skydiag::UniqueHandle thread(OpenThread(THREAD_GET_CONTEXT, FALSE, tid));
  CONTEXT context{};
  context.ContextFlags = CONTEXT_CONTROL;
  MEMORY_BASIC_INFORMATION region{};
  if (!thread || !GetThreadContext(thread.get(), &context) ||
      VirtualQueryEx(process, reinterpret_cast<LPCVOID>(context.Rsp), &region, sizeof(region)) != sizeof(region) ||
      region.State != MEM_COMMIT) {
    return false;
  }
  // The committed part of a stack is one region from the guard page to its base.
  const auto end = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
  try {
    std::vector<std::byte> stack(std::min<std::size_t>(end - context.Rsp, kMaxStackScanBytes));
    SIZE_T got = 0;
    return ReadProcessMemory(
             process, reinterpret_cast<LPCVOID>(context.Rsp), stack.data(), stack.size(), &got) != FALSE &&
      got == stack.size() && HoldsExceptionDispatch(stack, context.Rsp, dispatcher, code, exceptionAddress);
  } catch (const std::exception&) {  // no memory for the copy
    return false;
  }
}

}  // namespace skydiag::helper::internal
