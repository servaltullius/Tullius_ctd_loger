#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "Analyzer.h"
#include "ModalDialogWait.h"
#include "SkyrimDiagGameLocks.h"

namespace skydiag::dump_tool {

// ADR-0021: what an engine-lock wait reads from the dump for one game thread.
struct GameLockThreadInput
{
  std::uint32_t tid = 0;
  bool is_main_thread = false;
  // Its top frames, innermost first (the wait is told from these, as for the
  // main thread: ClassifyMainThreadWait).
  std::vector<ModalStackFrame> top_frames;
  // Every walked frame as module + offset, innermost first (empty module for
  // an address outside every module).
  std::vector<GameFrameRef> frames;
  // Its non-volatile registers ("RBX") and stack slots ("RSP+28"), in the
  // helper's order (shared/SkyrimDiagGameLocks.h).
  std::vector<std::pair<std::wstring, std::uint64_t>> roots;
  std::vector<FrameRegisters> frame_registers;  // parallel to frames, or empty
};

struct GameLockImage
{
  std::wstring module;  // "SkyrimSE.exe"
  std::uint64_t base = 0;
  // Writable data of the image, from the header the dump holds; empty means
  // no lock can be read.
  std::vector<skydiag::game_locks::AddressRange> writable;
  std::uint64_t end = 0;
  // Function extent from the dump's own .pdata. All addresses are absolute.
  std::function<std::optional<skydiag::game_locks::AddressRange>(std::uint64_t)> function_range;
  std::function<std::optional<std::uint64_t>(std::uint64_t)> function_id;
};

// Reads bytes the dump itself holds (never a local file: the data must be
// what the game had at the capture).
using DumpMemoryReader = std::function<bool(std::uint64_t address, void* destination, std::size_t size)>;

// Frames kept per thread for the signatures' anchors.
inline constexpr std::size_t kGameLockFrames = 32;
// Candidate locks kept per thread.
inline constexpr std::size_t kGameLockMaxCandidates = 16;

// The game threads waiting in a delay (a Sleep under a game-executable frame,
// which is how the engine's spin and read/write locks wait), each with the
// held locks its registers and stack top point at in the game's writable
// data: a BSSpinLock or a BSReadWriteLock held for write by another thread of
// the dump. owner_waiting is set when that owner is one of these threads.
std::vector<GameLockWaitThread> FindGameLockWaits(
  const std::vector<GameLockThreadInput>& threads,
  const GameLockImage& image,
  const DumpMemoryReader& read,
  const std::vector<std::uint32_t>& dumpThreadIds);

// A wait-for cycle among those threads: each waits on a lock (spin, or
// read/write held for write) that the next one holds, the last on one the
// first holds. Only owners that are themselves waiting count, so a single
// waiter, an owner that is still running and a stale pointer to a free lock
// close no cycle. The first cycle in thread order; empty when there is none.
std::vector<EngineLockDeadlockInfo::Link> FindEngineLockCycle(const std::vector<GameLockWaitThread>& waits);

enum class VerifiedLockFunctionKind { kLockRead, kLockWrite, kReadScope };

struct VerifiedLockFunction
{
  VerifiedLockFunctionKind kind;
  std::uint64_t id;
  std::size_t size;
  std::uint64_t fnv1a64;
  std::size_t register_index;
  std::uint64_t return_offset;
  std::size_t acquire_call_offset = 0;  // direct LockForRead call in a read scope
};

// ADR-0046. IDs locate candidate code and label frames. The dump's function
// size and code hash are the identity of a verified function.
inline constexpr VerifiedLockFunction kVerifiedLockFunctions[] = {
  { VerifiedLockFunctionKind::kLockRead, 68233, 0x70, 0x9A7F003A00887109ull, 3, 0x53 },
  { VerifiedLockFunctionKind::kLockWrite, 68234, 0x7E, 0x9B15381233F14F43ull, 3, 0x5B },
  { VerifiedLockFunctionKind::kReadScope, 12720, 0x9C, 0x9E4D3E81D8929396ull, 0, 0x6A, 0x30 },
};

std::uint64_t Fnv1a64(const std::uint8_t* bytes, std::size_t size);

inline constexpr bool FrameRegistersValid(std::uint64_t pc, std::uint64_t rip, bool innerFramesTrusted)
{
  return pc == rip && innerFramesTrusted;
}

inline constexpr bool CallerRegistersTrusted(bool innerFramesTrusted, bool foundUnwind)
{
  return innerFramesTrusted && foundUnwind;
}

class GameLockFunctionMatcher
{
public:
  struct Match
  {
    const VerifiedLockFunction* function = nullptr;
    skydiag::game_locks::AddressRange range;
    std::optional<std::uint64_t> acquire_target;
  };

  GameLockFunctionMatcher(
    const GameLockImage& image, DumpMemoryReader read,
    std::span<const VerifiedLockFunction> table = kVerifiedLockFunctions)
    : image_(image), read_(std::move(read)), table_(table)
  {}

  std::optional<Match> Find(std::uint64_t pc);
  std::optional<Match> FindWaitSite(const std::vector<ModalStackFrame>& frames);

private:
  const GameLockImage& image_;
  DumpMemoryReader read_;
  std::span<const VerifiedLockFunction> table_;
  std::unordered_map<std::uint64_t, Match> matches_;
};

std::vector<GameLockWaitThread> FindConfirmedGameLockWaits(
  const std::vector<GameLockThreadInput>& threads,
  const GameLockImage& image,
  GameLockFunctionMatcher& functions,
  const DumpMemoryReader& read,
  const std::vector<std::uint32_t>& dumpThreadIds);

EngineLockDeadlockInfo FindConfirmedEngineLockCycle(const std::vector<GameLockWaitThread>& waits);

void ApplyConfirmedGameLockWaits(
  const std::vector<GameLockThreadInput>& threads,
  const GameLockImage& image,
  GameLockFunctionMatcher& functions,
  const DumpMemoryReader& read,
  const std::vector<std::uint32_t>& dumpThreadIds,
  AnalysisResult& out);

// "SkyrimSE.exe+0x132c5a".
std::wstring GameFrameText(const GameFrameRef& frame);

// The deadlocked threads: the cycle's, else those the known pattern matched.
std::vector<std::uint32_t> EngineLockDeadlockThreads(const EngineLockDeadlockInfo& deadlock);

// A wait the report and the summary JSON list: one with a candidate lock, or
// one of the deadlocked threads. Dumps without the game's lock memory list
// none.
bool IsReportedGameLockWait(const GameLockWaitThread& wait, const EngineLockDeadlockInfo& deadlock);

// "5096, 18456" (language-neutral).
std::wstring JoinThreadIds(const std::vector<std::uint32_t>& tids);

// "spin lock" / "스핀 잠금"; "read/write lock held for write" / "쓰기로 잡힌 읽기/쓰기 잠금".
std::wstring DescribeEngineLockKind(const std::string& kind, bool en);

// The cycle in words: "thread 5096 waited for SkyrimSE.exe+0x2f3b8e8 (spin
// lock), held by thread 18456; thread 18456 waited for ..., held by thread 5096".
std::wstring DescribeEngineLockCycle(const EngineLockDeadlockInfo& deadlock, bool en);

std::wstring GameLockAddressText(
  std::wstring_view exe, std::uint64_t address, std::optional<std::uint64_t> rva);
std::wstring GameLockHolderFrameText(const GameLockHolderFrame& frame);

// Final consonant of the last digit in a decimal thread ID or hexadecimal address.
bool KoreanNumericHasBatchim(wchar_t last);

// Proximity is only a clue. The object size and lock membership are unknown.
struct NearbyLockObject
{
  std::wstring type;
  std::uint64_t offset = 0;
  bool seen_by_waiter = false;
  bool seen_by_owner = false;
  bool ambiguous = false;
};

NearbyLockObject FindNearbyLockObject(
  const EngineLockDeadlockInfo::Link& link, const std::vector<FreezeThreadObjects>& threads);

std::wstring DescribeConfirmedEngineLockCycle(
  const EngineLockDeadlockInfo& deadlock, bool en,
  const std::vector<FreezeThreadObjects>& objects = {});

std::wstring ComputeConfirmedEngineLockBucketKey(const EngineLockDeadlockInfo& deadlock);

}  // namespace skydiag::dump_tool
