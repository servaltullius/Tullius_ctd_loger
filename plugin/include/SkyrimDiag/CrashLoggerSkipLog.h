#pragma once

#include <atomic>
#include <cstdint>

namespace skydiag::plugin {

class CrashLoggerSkipLog
{
public:
  static constexpr std::uint64_t kIntervalMs = 10'000;

  // Zero means no event is due. A thread that loses the time slot still
  // contributes its skip to the next reported batch.
  std::uint64_t Note(std::uint64_t nowMs) noexcept
  {
    pending_.fetch_add(1, std::memory_order_relaxed);
    auto next = nextEventMs_.load(std::memory_order_relaxed);
    if (nowMs < next ||
        !nextEventMs_.compare_exchange_strong(next, nowMs + kIntervalMs, std::memory_order_relaxed)) {
      return 0;
    }
    return pending_.exchange(0, std::memory_order_relaxed);
  }

private:
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
  std::atomic<std::uint64_t> pending_{0};
  std::atomic<std::uint64_t> nextEventMs_{0};
};

}  // namespace skydiag::plugin
