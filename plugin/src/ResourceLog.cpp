#include "SkyrimDiag/ResourceLog.h"

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <string_view>

#include "SkyrimDiag/SharedMemory.h"
#include "SkyrimDiagResourcePath.h"
#include "SkyrimDiagShared.h"
#include "SkyrimDiag/PerformanceCounter.h"

namespace skydiag::plugin {
namespace {

// Separate read-mostly throttle settings from the hot per-open counters so
// streaming threads writing g_windowSeen/g_sampleCounter do not bounce the
// settings cache line.
alignas(64) std::atomic_bool g_adaptiveThrottleEnabled{ true };
std::atomic_uint32_t g_throttleHighWatermarkPerSec{ 1500 };
std::atomic_uint32_t g_throttleMaxSampleDivisor{ 8 };
alignas(64) std::atomic_uint64_t g_windowStartQpc{ 0 };
std::atomic_uint32_t g_windowSeen{ 0 };
std::atomic_uint32_t g_sampleCounter{ 0 };

std::uint64_t QpcFreqNow() noexcept
{
  LARGE_INTEGER li{};
  QueryPerformanceFrequency(&li);
  return static_cast<std::uint64_t>(li.QuadPart);
}

bool ShouldRecordResourceEvent(const skydiag::SharedLayout* shm, std::uint64_t nowQpc) noexcept
{
  if (!g_adaptiveThrottleEnabled.load()) {
    return true;
  }

  std::uint64_t qpcFreq = (shm && shm->header.qpc_freq != 0) ? shm->header.qpc_freq : QpcFreqNow();
  if (qpcFreq == 0) {
    return true;
  }

  std::uint64_t start = g_windowStartQpc.load();
  if (start == 0 || nowQpc < start || (nowQpc - start) >= qpcFreq) {
    if (g_windowStartQpc.compare_exchange_strong(start, nowQpc)) {
      g_windowSeen.store(0);
      g_sampleCounter.store(0);
    }
  }

  const std::uint32_t seen = g_windowSeen.fetch_add(1) + 1;
  const std::uint32_t highWatermark = g_throttleHighWatermarkPerSec.load();
  if (highWatermark == 0 || seen <= highWatermark) {
    return true;
  }

  std::uint32_t maxDivisor = g_throttleMaxSampleDivisor.load();
  if (maxDivisor < 2) {
    maxDivisor = 2;
  }
  const std::uint32_t overflow = seen - highWatermark;
  std::uint32_t divisor = 2 + (overflow / highWatermark);
  if (divisor > maxDivisor) {
    divisor = maxDivisor;
  }

  const std::uint32_t token = g_sampleCounter.fetch_add(1) + 1;
  return (token % divisor) == 0;
}

}  // namespace

void ConfigureResourceLogThrottle(
  bool enableAdaptive,
  std::uint32_t highWatermarkPerSec,
  std::uint32_t maxSampleDivisor) noexcept
{
  g_adaptiveThrottleEnabled.store(enableAdaptive);
  g_throttleHighWatermarkPerSec.store(highWatermarkPerSec);
  g_throttleMaxSampleDivisor.store(std::max<std::uint32_t>(2u, maxSampleDivisor));
}

void NoteResourceOpen(std::string_view pathUtf8) noexcept
{
  if (pathUtf8.empty()) {
    return;
  }
  if (!IsInterestingResourcePath(pathUtf8)) {
    return;
  }

  auto* shm = GetShared();
  if (!shm) {
    return;
  }
  if ((shm->header.state_flags & skydiag::kState_Frozen) != 0u) {
    return;
  }
  char norm[skydiag::kResourcePathMaxBytes]{};
  std::size_t normLen = 0;
  // The hook hands over the game's ANSI path bytes (SkyrimDiagResourcePath.h).
  const std::uint64_t h = skydiag::NormalizeResourcePath(pathUtf8, GetACP(), norm, sizeof(norm), normLen);
  if (normLen == 0 || norm[0] == '\0') {
    return;
  }

  // Record successful loose script opens independently. Script bursts
  // during startup must never displace or throttle meshes and animations.
  if (ToLowerAscii(pathUtf8.back()) == 'x' && ToLowerAscii(pathUtf8[pathUtf8.size() - 2]) == 'e') {
    auto& scripts = reinterpret_cast<skydiag::ExtendedLayout*>(shm)->scripts;
    if (scripts.magic != skydiag::kScriptTraceMagic || normLen >= sizeof(norm) - 1) return;
    auto* cursor = reinterpret_cast<volatile LONG*>(&scripts.write_index);
    const auto idx = static_cast<std::uint32_t>(InterlockedIncrement(cursor)) - 1u;
    auto& entry = scripts.entries[idx % skydiag::kScriptCapacity];
    auto* seq = reinterpret_cast<volatile LONG*>(&entry.seq);
    const auto prior = entry.seq;
    const auto committed = idx * 2u;
    const auto pending = committed | 1u;
    if ((prior & 1u) || static_cast<std::uint32_t>(scripts.write_index - idx) > skydiag::kScriptCapacity ||
        InterlockedCompareExchange(seq, static_cast<LONG>(pending), static_cast<LONG>(prior)) !=
          static_cast<LONG>(prior)) return;
    entry.tid = GetCurrentThreadId();
    entry.qpc = QpcNow();
    entry.path_hash = h;
    std::memcpy(entry.path_utf8, norm, sizeof(norm));
    InterlockedExchange(seq, static_cast<LONG>(committed));
    return;
  }

  // Dedup adjacent duplicates (best-effort) before the throttle: a file the
  // game reopens in a loop is never recorded twice anyway, and counting it
  // raised the sampling divisor until new files right before a crash were
  // dropped.
  const std::uint32_t prevIdx = shm->resources.write_index;
  if (prevIdx != 0) {
    const auto& prev = shm->resources.entries[(prevIdx - 1) % skydiag::kResourceCapacity];
    if ((prev.seq & 1u) == 0u && prev.path_hash == h) {
      return;
    }
  }

  const std::uint64_t nowQpc = QpcNow();
  if (!ShouldRecordResourceEvent(shm, nowQpc)) {
    return;
  }

  const auto idx = static_cast<std::uint32_t>(
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shm->resources.write_index)) - 1);

  auto& e = shm->resources.entries[idx % skydiag::kResourceCapacity];
  const std::uint32_t seq = idx * 2u;

  e.seq = seq | 1u;
  e.tid = GetCurrentThreadId();
  e.qpc = nowQpc;
  e.path_hash = h;
  std::memset(e.path_utf8, 0, sizeof(e.path_utf8));
  std::memcpy(e.path_utf8, norm, std::min<std::size_t>(sizeof(e.path_utf8) - 1, normLen));
  e.seq = seq;
}

}  // namespace skydiag::plugin
