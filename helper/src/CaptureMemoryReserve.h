#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>

namespace skydiag::helper::internal {

// ADR-0049: a dump of a heavily modded game takes the helper about 39 MB more
// than it holds while waiting (measured), and the analyzer it starts next about
// 50 MB. A game that has used up the PC's commit limit leaves room for neither,
// so the helper takes this much when it attaches and gives it back when a
// capture begins. The pages are committed but never touched: they use up
// commit, not RAM. The helper loop's thread calls all of these.
class CaptureMemoryReserve
{
public:
  static constexpr std::size_t kBytes = std::size_t{ 64 } * 1024 * 1024;
  // Time for the capture and its analyzer to be done with the memory.
  static constexpr std::uint64_t kRetakeDelayMs = 60'000;

  CaptureMemoryReserve() = default;
  ~CaptureMemoryReserve() { Free(); }
  CaptureMemoryReserve(const CaptureMemoryReserve&) = delete;
  CaptureMemoryReserve& operator=(const CaptureMemoryReserve&) = delete;

  // False, with the reason in GetLastError, when the PC has no room for it.
  bool Hold() noexcept
  {
    if (!block_) {
      block_ = VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    return block_ != nullptr;
  }

  // A capture begins at `nowTick` (GetTickCount64).
  void Release(std::uint64_t nowTick) noexcept
  {
    Free();
    retakeTick_ = nowTick + kRetakeDelayMs;
  }

  // Takes the memory again once the last capture is long over; a PC with no
  // room for it is asked again after the same delay.
  void Retake(std::uint64_t nowTick) noexcept
  {
    if (!block_ && nowTick >= retakeTick_ && !Hold()) {
      retakeTick_ = nowTick + kRetakeDelayMs;
    }
  }

  bool Held() const noexcept { return block_ != nullptr; }

private:
  void Free() noexcept
  {
    if (block_) {
      VirtualFree(block_, 0, MEM_RELEASE);
      block_ = nullptr;
    }
  }

  void* block_ = nullptr;
  std::uint64_t retakeTick_ = 0;
};

inline CaptureMemoryReserve& CaptureMemory()
{
  static CaptureMemoryReserve reserve;
  return reserve;
}

}  // namespace skydiag::helper::internal
