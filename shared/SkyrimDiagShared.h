#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace skydiag {

inline constexpr std::uint32_t kMagic = 0x53444941u;  // 'SDIA'
inline constexpr std::uint32_t kVersion = 4;
inline constexpr std::uint32_t kEventCapacity = 1u << 16;  // 65536
inline constexpr std::uint32_t kResourceCapacity = 256;
inline constexpr std::uint32_t kResourcePathMaxBytes = 260;  // UTF-8, null-terminated (best-effort)

// Heartbeat payload: a = flags, b = game main TID, c = cumulative main
// thread CPU time in 100 ns ticks when d has this tag. Old captures have d=0.
inline constexpr std::uint64_t kHeartbeatCpuSample = 0x43505531u;

enum class EventType : std::uint16_t {
  kInvalid = 0,

  kSessionStart = 1,
  kHeartbeat = 2,

  kMenuOpen = 10,
  kMenuClose = 11,

  kLoadStart = 20,
  kLoadEnd = 21,
  // ADR-0025: SKSE's PreLoadGame (the save, SkyrimDiagSaveLoad.h) and
  // PostLoadGame (a: 1 when the load succeeded). Additive like kCloseRequest.
  kSaveLoadStart = 22,
  kSaveLoadEnd = 23,

  kCellChange = 30,
  kNote = 40,
  kPerfHitch = 50,  // long main-thread stall / stutter
  kModuleLoad = 60,
  kModuleUnload = 61,
  kThreadCreate = 70,
  kThreadExit = 71,
  kFirstChanceException = 80,
  kCrashLoggerSoftwareExceptionSkipped = 81,  // a: code, b: address, c: batched skip count
  // ADR-0045: pushed by the faulting thread just before the kCrash event of a
  // fault it recorded on one of Crash Logger's own threads. a: code, b: address
  kCrashOnCrashLoggerThread = 82,
  // ADR-0022: the player asked the game to close (SkyrimDiagCloseRequest.h).
  // Additive like kFirstChanceException: the layout is unchanged and older
  // readers skip a type they do not know, so kVersion stays.
  kCloseRequest = 90,

  kCrash = 100,
  kHangMark = 200,
};

// The game main thread an event names, or 0. SessionStart is pushed on it
// while the plugin loads. A Heartbeat carries it in payload.b: the heartbeat
// task itself runs on a job thread on AE (1.6.1170 hands SKSE tasks to
// BSJobs threads), so the event's own tid is not the main thread, and neither
// is the tid of menu or hitch events. Heartbeats before v0.2.68-rc2 carry 0.
// The ring keeps kEventCapacity events, so a long session can lose
// SessionStart; a Heartbeat comes every 60 s.
constexpr std::uint32_t MainThreadIdFromEvent(std::uint16_t type, std::uint32_t tid, std::uint64_t payloadB) noexcept
{
  switch (static_cast<EventType>(type)) {
    case EventType::kHeartbeat:
      return static_cast<std::uint32_t>(payloadB & 0xFFFFFFFFu);
    case EventType::kSessionStart:
      return tid;
    default:
      return 0u;
  }
}

enum StateFlags : std::uint32_t {
  kState_None = 0,
  // Protocol v4 incident ownership/acknowledgement bit.
  //
  // The plugin claims an incident with a compare-exchange from clear to set
  // before touching CrashInfo. While set, later exceptions must not replace
  // the owned record. The helper clears this bit only after it deliberately
  // rejects or abandons that committed incident; that clear is the ACK/reset
  // which permits a later incident to claim the slot.
  kState_Frozen = 1u << 0,
  kState_Loading = 1u << 1,  // loading screen/menu detected
  kState_InMenu = 1u << 2,   // any menu open detected
  // Additive availability flags. Older v4 readers ignore unknown bits.
  kState_MessagingMissing = 1u << 3,
  kState_ListenerRejected = 1u << 4,
  kState_MenuSinkUnavailable = 1u << 5,
  kState_HelperProgressDelayed = 1u << 6,
  // Sticky lifecycle signals. A restarted helper sees these even after
  // the corresponding events roll out of the blackbox (v4 additive).
  kState_SksePluginsLoaded = 1u << 7,
  kState_PlayRequested = 1u << 8,
};

inline bool TryClaimCrashIncidentOwnership(
  volatile std::uint32_t* stateFlags) noexcept
{
  if (!stateFlags) {
    return false;
  }

  static_assert(sizeof(LONG) == sizeof(std::uint32_t));
  auto* const flags = reinterpret_cast<volatile LONG*>(stateFlags);
  LONG observed = InterlockedCompareExchange(flags, 0, 0);
  for (;;) {
    if ((static_cast<std::uint32_t>(observed) & kState_Frozen) != 0u) {
      return false;
    }

    const LONG desired = static_cast<LONG>(
      static_cast<std::uint32_t>(observed) | kState_Frozen);
    const LONG exchanged = InterlockedCompareExchange(flags, desired, observed);
    if (exchanged == observed) {
      return true;
    }
    observed = exchanged;
  }
}

struct EventPayload {
  std::uint64_t a = 0;
  std::uint64_t b = 0;
  std::uint64_t c = 0;
  std::uint64_t d = 0;
};

// Seqlock-style: seq odd=writing, even=committed
struct BlackboxEvent {
  volatile std::uint32_t seq = 0;
  std::uint32_t tid = 0;
  std::uint64_t qpc = 0;
  std::uint16_t type = 0;
  std::uint16_t size = 0;
  std::uint32_t reserved = 0;
  EventPayload payload{};
};

static_assert(std::is_trivially_copyable_v<BlackboxEvent>);

struct ResourceEntry {
  // Seqlock-style: seq odd=writing, even=committed
  volatile std::uint32_t seq = 0;
  std::uint32_t tid = 0;
  std::uint64_t qpc = 0;
  std::uint64_t path_hash = 0;  // FNV1a64 of normalized path (best-effort)
  char path_utf8[kResourcePathMaxBytes]{};  // best-effort, may be truncated
};

static_assert(std::is_trivially_copyable_v<ResourceEntry>);

struct ResourceLog {
  volatile std::uint32_t write_index = 0;  // monotonically increases
  std::uint32_t reserved = 0;
  ResourceEntry entries[kResourceCapacity]{};
};

static_assert(std::is_trivially_copyable_v<ResourceLog>);

struct CrashInfo {
  std::uint32_t exception_code = 0;
  std::uint32_t faulting_tid = 0;
  std::uint64_t exception_addr = 0;

  // Best-effort copies for an out-of-proc minidump exception stream.
  EXCEPTION_RECORD exception_record{};
  CONTEXT context{};
};

struct SharedHeader {
  std::uint32_t magic = kMagic;
  std::uint32_t version = kVersion;
  std::uint32_t pid = 0;
  std::uint32_t capacity = kEventCapacity;

  std::uint64_t qpc_freq = 0;
  std::uint64_t start_qpc = 0;

  volatile std::uint64_t last_heartbeat_qpc = 0;  // last SKSE UI task (can be a worker on AE)
  volatile std::uint32_t state_flags = 0;

  volatile std::uint32_t write_index = 0;  // monotonically increases
  // Protocol v4 crash publication:
  //   1. CAS-claim kState_Frozen (the single incident-ownership point).
  //   2. Publish CrashInfo under this seqlock.
  //   3. Signal the helper after the even committed sequence is visible.
  //
  // odd=writer active, even=committed. Zero means no crash has been published
  // yet; each ACKed-and-rearmed incident advances the committed sequence by
  // two. The helper ACK/reset clears kState_Frozen but leaves this generation
  // intact so stable-snapshot validation remains possible.
  volatile std::uint32_t crash_seq = 0;
  volatile std::uint32_t hang_seq = 0;     // helper can bump when it takes hang dump

  CrashInfo crash{};
};

struct SharedLayout {
  SharedHeader header{};
  BlackboxEvent events[kEventCapacity]{};
  ResourceLog resources{};
};

static_assert(std::is_trivially_copyable_v<SharedLayout>);

// Optional v4 suffix. Old mappings and dumps end after SharedLayout.
inline constexpr std::uint32_t kScriptTraceMagic = 0x31584550u;  // PEX1
inline constexpr std::uint32_t kScriptCapacity = 64;
struct ScriptTrace {
  std::uint32_t magic = 0;
  volatile std::uint32_t write_index = 0;
  ResourceEntry entries[kScriptCapacity]{};
};
struct ExtendedLayout {
  SharedLayout prefix{};
  ScriptTrace scripts{};
};
static_assert(offsetof(ExtendedLayout, scripts) == sizeof(SharedLayout));
static_assert(alignof(ExtendedLayout) == alignof(SharedLayout));

}  // namespace skydiag
