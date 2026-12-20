#pragma once

#include <cstdint>

namespace skydiag::progress {

// Optional side channel. It conveys activity, never authority to start a
// second helper. The singleton mutex remains the sole presence check.
enum class Stage : std::uint8_t { Unknown, Starting, Monitoring, Dump, Trace, Shutdown, GrassCache };

constexpr const char* Name(Stage stage) noexcept
{
  switch (stage) {
    case Stage::Starting: return "startup";
    case Stage::Monitoring: return "monitoring";
    case Stage::Dump: return "dump";
    case Stage::Trace: return "ETW";
    case Stage::Shutdown: return "shutdown";
    case Stage::GrassCache: return "grass-cache";
    default: return "unknown";
  }
}

constexpr std::uint64_t TimeoutMs(Stage stage) noexcept
{
  switch (stage) {
    case Stage::Starting:
    case Stage::Shutdown: return 120'000;
    case Stage::Dump: return 900'000;  // full-memory dumps can take minutes
    case Stage::Trace: return 300'000;
    default: return 30'000;
  }
}

struct Sample
{
  Stage stage = Stage::Unknown;
  std::uint64_t tick = 0;
};

class Monitor
{
public:
  enum class Event { None, Delayed, Recovered, Unavailable };

  Event Observe(std::uint64_t now, Sample sample) noexcept
  {
    if (sample.stage == Stage::Unknown || sample.tick == 0 || now < sample.tick) {
      const bool wasDelayed = delayed_;
      *this = {};
      return wasDelayed ? Event::Unavailable : Event::None;
    }
    if (now - sample.tick < TimeoutMs(sample.stage)) {
      const bool wasDelayed = delayed_;
      *this = {};
      return wasDelayed ? Event::Recovered : Event::None;
    }
    // Require another observation of the same stale tick. In particular,
    // one delayed wake-up after sleep or a debugger pause is not a stall.
    if (sample.tick != stale_.tick || sample.stage != stale_.stage) {
      stale_ = sample;
      firstObserved_ = now;
    } else if (!delayed_ && now >= firstObserved_ && now - firstObserved_ >= 2'000) {
      delayed_ = true;
      return Event::Delayed;
    }
    return Event::None;
  }

private:
  Sample stale_{};
  std::uint64_t firstObserved_ = 0;
  bool delayed_ = false;
};

}  // namespace skydiag::progress

#ifdef _WIN32
#include "SkyrimDiagHandle.h"
#include "SkyrimDiagProtocol.h"

namespace skydiag::progress {

// One aligned 64-bit word, [GetTickCount64 in ms:56][stage:8]. The helper
// owns this versioned mapping for exactly one session. A viewer never holds
// a mapping open across polls, so a departed helper cannot look alive.
inline constexpr wchar_t kSuffix[] = L"_HELPER_PROGRESS_V1";
inline thread_local volatile LONG64* currentWord = nullptr;
inline thread_local Stage currentStage = Stage::Unknown;

inline void Publish(Stage stage) noexcept
{
  if (!currentWord) return;
  currentStage = stage;
  const auto word = (GetTickCount64() << 8) | static_cast<std::uint8_t>(stage);
  InterlockedExchange64(currentWord, static_cast<LONG64>(word));
}

class Publisher
{
public:
  explicit Publisher(std::uint32_t pid) noexcept
  {
    if (!pid || currentWord) return;
    try {
      const auto name = protocol::MakeKernelName(pid, kSuffix);
      mapping_.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LONG64), name.c_str()));
      if (!mapping_) return;
      view_ = MapViewOfFile(mapping_.get(), FILE_MAP_WRITE, 0, 0, sizeof(LONG64));
      currentWord = static_cast<volatile LONG64*>(view_);
      Publish(Stage::Starting);
    } catch (...) {
      // Optional diagnostics must not interrupt capture.
      OutputDebugStringW(L"SkyrimDiag: helper progress reporting is unavailable.\n");
    }
  }
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;
  ~Publisher()
  {
    if (!view_) return;
    currentWord = nullptr;
    currentStage = Stage::Unknown;
    UnmapViewOfFile(view_);
  }
  bool Available() const noexcept { return view_ != nullptr; }

private:
  UniqueHandle mapping_;
  void* view_ = nullptr;
};

class ScopedStage
{
public:
  explicit ScopedStage(Stage stage) noexcept : previous_(currentStage) { Publish(stage); }
  ScopedStage(const ScopedStage&) = delete;
  ScopedStage& operator=(const ScopedStage&) = delete;
  ~ScopedStage() { Publish(previous_); }
private:
  Stage previous_;
};

inline Sample Read(const wchar_t* name) noexcept
{
  const UniqueHandle mapping(OpenFileMappingW(FILE_MAP_READ, FALSE, name));
  if (!mapping) return {};
  const auto* view = MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, sizeof(LONG64));
  if (!view) return {};
  static_assert(sizeof(void*) == 8, "aligned 64-bit loads require the x64 game");
  const auto word = static_cast<std::uint64_t>(*static_cast<const volatile LONG64*>(view));
  UnmapViewOfFile(view);
  const auto stage = static_cast<Stage>(word & 0xffu);
  if (stage < Stage::Starting || stage > Stage::GrassCache) return {};
  return {stage, word >> 8};
}

}  // namespace skydiag::progress
#endif
