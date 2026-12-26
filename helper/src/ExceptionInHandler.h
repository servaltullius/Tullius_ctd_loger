#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace skydiag::helper::internal {

// ADR-0055: whether a thread of the game is still handling an exception. For
// each exception Windows puts a CONTEXT and the EXCEPTION_RECORD on the
// thread's stack and runs ntdll's KiUserExceptionDispatcher there, which calls
// the handlers. As long as one of them runs, both lie above the thread's stack
// pointer. After the exception was handled they are below it, or overwritten.

// The code of KiUserExceptionDispatcher. ntdll.dll is at one address in every
// process of a Windows session, so this process's own is the game's. Empty when
// it is not found.
struct DispatcherRange
{
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
};
DispatcherRange FindExceptionDispatcher() noexcept;

// Whether `stack`, a thread's stack from its stack pointer (`address`) up,
// holds the dispatch of the exception `code` at `exceptionAddress`: its record
// behind a CONTEXT whose lower neighbor is the return address of the call the
// dispatcher made. A CONTEXT that code saved for itself has no such neighbor.
bool HoldsExceptionDispatch(
  std::span<const std::byte> stack,
  std::uint64_t address,
  const DispatcherRange& dispatcher,
  std::uint32_t code,
  std::uint64_t exceptionAddress) noexcept;

// Reads the thread's stack pointer and stack from outside, without suspending
// it. False when they cannot be read. A frame that never wrote part of its
// buffers can keep an old dispatch in the stack in use, so true also needs a
// stopped heartbeat before anything is captured because of it.
bool IsThreadHandlingException(
  HANDLE process,
  std::uint32_t tid,
  std::uint32_t code,
  std::uint64_t exceptionAddress) noexcept;

}  // namespace skydiag::helper::internal
