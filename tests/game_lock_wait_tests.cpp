// ADR-0021: engine-lock deadlocks. The helper's choice of game-data windows
// and the lock decoding (shared/SkyrimDiagGameLocks.h), and the analyzer's
// waits and wait-for cycle (GameLockWait.h), on hand-built memory shaped like
// the published 1.5.97 captures (FreezeLogger case study, appendix A).

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "GameLockWait.h"
#include "SkyrimDiagGameLocks.h"

namespace {

namespace locks = skydiag::game_locks;
using skydiag::dump_tool::EngineLockDeadlockInfo;
using skydiag::dump_tool::FindEngineLockCycle;
using skydiag::dump_tool::FindGameLockWaits;
using skydiag::dump_tool::GameFrameRef;
using skydiag::dump_tool::GameLockImage;
using skydiag::dump_tool::GameLockThreadInput;
using skydiag::dump_tool::GameLockWaitThread;
using skydiag::dump_tool::ModalStackFrame;

void Require(bool condition, const char* message)
{
  if (!condition) {
    std::fprintf(stderr, "FAILED: %s\n", message);
    throw std::runtime_error(message);
  }
}

constexpr std::uint64_t kBase = 0x140000000ull;
constexpr std::uint64_t kDataBegin = kBase + 0x1E00000ull;
constexpr std::uint64_t kDataEnd = kBase + 0x3100000ull;
constexpr std::uint64_t kLockA = kBase + 0x2EFF8E0ull;  // spin lock
constexpr std::uint64_t kLockB = kBase + 0x2F3B8E8ull;  // spin lock
constexpr std::uint64_t kRwLock = kBase + 0x2F3B8F0ull;

// A PE header with .text (code), .rdata (read-only), .data (writable) and a
// writable executable section that must not count.
std::vector<std::uint8_t> PeHeader()
{
  std::vector<std::uint8_t> header(locks::kHeaderBytes, 0);
  header[0] = 'M';
  header[1] = 'Z';
  const std::uint32_t nt = 0x100;
  std::memcpy(header.data() + 0x3C, &nt, 4);
  std::memcpy(header.data() + nt, "PE\0\0", 4);
  const std::uint16_t count = 4;
  const std::uint16_t optionalSize = 0xF0;
  std::memcpy(header.data() + nt + 6, &count, 2);
  std::memcpy(header.data() + nt + 20, &optionalSize, 2);
  struct Section
  {
    std::uint32_t va;
    std::uint32_t size;
    std::uint32_t characteristics;
  };
  const Section sections[] = {
    { 0x1000, 0x174D938, 0x60000020 },              // .text: code, execute, read
    { 0x1750000, 0x6A0000, 0x40000040 },            // .rdata: read
    { 0x1E00000, 0x12FF800, 0xC0000040 },           // .data: read, write (rounded up to a page)
    { 0x3200000, 0x1000, 0xE0000020 },              // write + execute: not data
  };
  std::size_t at = nt + 24 + optionalSize;
  for (const auto& s : sections) {
    std::memcpy(header.data() + at + 8, &s.size, 4);
    std::memcpy(header.data() + at + 12, &s.va, 4);
    std::memcpy(header.data() + at + 36, &s.characteristics, 4);
    at += 40;
  }
  return header;
}

void TestWritableSections()
{
  const auto header = PeHeader();
  const auto writable = locks::WritableSections(header.data(), header.size(), kBase);
  Require(writable.size() == 1u, "Only the writable, non-executable section");
  Require(writable[0].begin == kDataBegin && writable[0].end == kDataEnd, "Rounded up to whole pages");
  Require(locks::PointsIntoWritable(writable, kLockB), "A lock in .data");
  Require(!locks::PointsIntoWritable(writable, kBase + 0x132C5A), "Code is not data");
  Require(!locks::PointsIntoWritable(writable, kLockB + 1), "Unaligned");
  Require(!locks::PointsIntoWritable(writable, kDataEnd - 4), "All 8 bytes inside");
  Require(locks::PointsIntoWritable(writable, kDataEnd - 8), "The last lock of the section");

  auto broken = header;
  broken[0] = 'X';
  Require(locks::WritableSections(broken.data(), broken.size(), kBase).empty(), "Not a PE header");
  auto truncated = header;
  const std::uint32_t far = 0x2000;
  std::memcpy(truncated.data() + 0x3C, &far, 4);
  Require(locks::WritableSections(truncated.data(), truncated.size(), kBase).empty(), "NT header out of range");
  Require(locks::WritableSections(nullptr, 0, kBase).empty(), "No bytes");
}

void TestSelectWindows()
{
  const std::vector<locks::AddressRange> writable = { { kDataBegin, kDataEnd } };
  locks::WindowStats stats{};
  // A spin lock and the read/write lock next to it share a window; a value
  // in code, a heap pointer and a number are skipped; the same window is not
  // taken twice; a value whose 8 bytes cross into the next window takes both.
  const std::vector<std::vector<std::uint64_t>> values = {
    { kLockB, kBase + 0x132C5A, 0x25C4B8BA838ull, 3u, kRwLock },
    { kLockB, kDataBegin + 0x3C },
  };
  const auto windows = locks::SelectWindows(writable, values, &stats);
  Require(windows.size() == 3u, "Three windows");
  Require(windows[0].base == (kLockB & ~0x3Full) && windows[0].size == 0x40, "Aligned 64-byte window");
  Require(windows[1].base == kDataBegin && windows[2].base == kDataBegin + 0x40, "A lock across two windows");
  Require(stats.pointers == 4u && stats.windows == 3u && stats.bytes == 0xC0u && !stats.budget_reached,
    "Pointers counted, bytes counted");

  // Per-thread and total caps.
  std::vector<std::uint64_t> many;
  for (std::uint64_t i = 0; i < 100; ++i) {
    many.push_back(kDataBegin + i * 0x100);
  }
  const auto capped = locks::SelectWindows(writable, { many }, &stats);
  Require(capped.size() == locks::kMaxWindowsPerThread && stats.budget_reached, "Per-thread cap");
  std::vector<std::vector<std::uint64_t>> threads;
  for (std::uint64_t t = 0; t < 8; ++t) {
    std::vector<std::uint64_t> v;
    for (std::uint64_t i = 0; i < 32; ++i) {
      v.push_back(kDataBegin + (t * 32 + i) * 0x100);
    }
    threads.push_back(std::move(v));
  }
  const auto total = locks::SelectWindows(writable, threads, &stats);
  Require(total.size() == locks::kMaxWindows && stats.budget_reached, "Total cap");
  Require(stats.bytes <= locks::kMaxBytes, "Byte cap");
  Require(locks::SelectWindows({}, values, &stats).empty() && stats.pointers == 0u, "No writable data, nothing");
}

void TestDecodeLocks()
{
  auto held = locks::DecodeHeldLock(18456u, 1u);
  Require(held.kind == locks::HeldKind::kSpin && held.owner == 18456u && held.count == 1u, "A held spin lock");
  held = locks::DecodeHeldLock(5096u, 0x80000001u);
  Require(held.kind == locks::HeldKind::kRwWrite && held.owner == 5096u && held.count == 1u, "Held for write");
  Require(locks::DecodeHeldLock(0u, 0u).kind == locks::HeldKind::kNone, "Free");
  Require(locks::DecodeHeldLock(256u, 0u).kind == locks::HeldKind::kNone, "A stale owner with no count");
  Require(locks::DecodeHeldLock(0u, 1u).kind == locks::HeldKind::kNone, "Read-held names no owner");
  Require(locks::DecodeHeldLock(7u, 0x90000001u).kind == locks::HeldKind::kNone, "Unknown flag bits");
  Require(locks::DecodeHeldLock(7u, 0x12345678u).kind == locks::HeldKind::kNone, "A count no lock has");
  Require(locks::RwReaders(0u, 2u) == 2u, "Two readers");
  Require(!locks::RwReaders(0u, 0u) && !locks::RwReaders(9u, 1u) && !locks::RwReaders(0u, 0x80000001u),
    "Free, a writer, or held for write");
  Require(locks::InDelayStub(0x7FF82DFC1D24ull, 0x7FF82DFC1D10ull), "Just after the syscall");
  Require(!locks::InDelayStub(0x7FF82DFC1D40ull, 0x7FF82DFC1D10ull) && !locks::InDelayStub(5, 0), "Elsewhere");
}

ModalStackFrame System(std::wstring module, std::wstring symbol, std::uint64_t displacement)
{
  ModalStackFrame frame{};
  frame.has_module = true;
  frame.module_filename = std::move(module);
  frame.symbol = std::move(symbol);
  frame.displacement = displacement;
  frame.is_system = true;
  return frame;
}

ModalStackFrame Exe()
{
  ModalStackFrame frame{};
  frame.has_module = true;
  frame.module_filename = L"SkyrimSE.exe";
  frame.is_game_exe = true;
  return frame;
}

// A game thread sleeping in the engine's lock wait: NtDelayExecution,
// RtlDelayExecution, SleepEx, then game frames (offsets given). With a
// caller below the lock function, a last stack slot holds the return address
// into it (the end of the lock function's frame), after the given roots.
GameLockThreadInput Sleeper(
  std::uint32_t tid,
  std::vector<std::uint64_t> exeFrames,
  std::vector<std::pair<std::wstring, std::uint64_t>> roots)
{
  GameLockThreadInput input{};
  input.tid = tid;
  input.top_frames = { System(L"ntdll.dll", L"NtDelayExecution", 0x14),
    System(L"ntdll.dll", L"RtlDelayExecution", 0x34), System(L"KERNELBASE.dll", L"SleepEx", 0x91) };
  input.frames = { { L"ntdll.dll", 0x9D1D24 }, { L"ntdll.dll", 0x9A1234 }, { L"KERNELBASE.dll", 0x2E40F } };
  for (const auto offset : exeFrames) {
    auto frame = Exe();
    frame.pc = kBase + offset;
    input.top_frames.push_back(frame);
    input.frames.push_back(GameFrameRef{ L"SkyrimSE.exe", offset });
  }
  input.roots = std::move(roots);
  if (exeFrames.size() >= 2u) {
    input.roots.emplace_back(L"RSP+3F8", kBase + exeFrames[1]);
  }
  return input;
}

struct Memory
{
  std::map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> words;
  bool operator()(std::uint64_t address, void* destination, std::size_t size) const
  {
    const auto it = words.find(address);
    if (it == words.end() || size != 8) {
      return false;
    }
    const std::uint32_t pair[2] = { it->second.first, it->second.second };
    std::memcpy(destination, pair, 8);
    return true;
  }
};

GameLockImage Image()
{
  GameLockImage image{};
  image.module = L"SkyrimSE.exe";
  image.base = kBase;
  image.writable = { { kDataBegin, kDataEnd } };
  return image;
}

const std::vector<std::uint32_t> kDumpTids = { 13584u, 5096u, 18456u, 13052u, 28176u, 777u };

// The FreezeLogger capture: 5096 holds LockA and spins on LockB, 18456 holds
// LockB and spins on LockA; 13052 and 28176 queue behind them; every stack
// also holds stale values that look like locks.
void TestAbbaCycle()
{
  Memory memory;
  memory.words = {
    { kLockA, { 5096u, 1u } },
    { kLockB, { 18456u, 1u } },
    { kBase + 0x2F37EA0ull, { 256u, 0u } },  // stale: owner 256, not held
    { kBase + 0x2F00000ull, { 777u, 1u } },  // held by a thread that is not waiting
  };
  const std::vector<GameLockThreadInput> threads = {
    Sleeper(5096, { 0x132C5A, 0x6D9750, 0x297DDB, 0x22D176, 0x2971A4 },
      { { L"RSI", 0x842A444000ull }, { L"RSP+20", kBase + 0x2F37EA0ull }, { L"RSP+88", kLockB },
        { L"RSP+90", kBase + 0x2F00000ull } }),
    Sleeper(18456, { 0x132C5A, 0x296C3D, 0x6025FB, 0x61C780, 0x6EF480 },
      { { L"RBX", 0x842F8FF5B0ull }, { L"RSP+40", kLockA }, { L"RSP+48", kLockA } }),
    Sleeper(13052, { 0x132C5A, 0x6D9750 }, { { L"RSP+88", kLockB } }),
    Sleeper(28176, { 0x132C5A, 0x296C3D }, { { L"RSP+40", kLockA } }),
  };
  const auto waits = FindGameLockWaits(threads, Image(), memory, kDumpTids);
  Require(waits.size() == 4u, "Four game threads in the lock wait");
  Require(waits[0].wait_module == L"SkyrimSE.exe" && waits[0].wait_offset == 0x132C5A, "Wait site");
  Require(waits[0].frames.size() == 5u && waits[0].frames[4].offset == 0x2971A4, "Frames from the wait site");
  Require(waits[0].candidates.size() == 2u, "The stale lock is left out");
  Require(waits[0].candidates[0].rva == 0x2F3B8E8ull && waits[0].candidates[0].owner_tid == 18456u &&
            waits[0].candidates[0].kind == "spin" && waits[0].candidates[0].owner_waiting &&
            waits[0].candidates[0].location == L"RSP+88",
    "LockB, held by a waiting thread");
  Require(waits[0].candidates[1].owner_tid == 777u && !waits[0].candidates[1].owner_waiting,
    "A lock whose owner is not waiting");
  Require(waits[1].candidates.size() == 1u, "The same lock once");

  const auto cycle = FindEngineLockCycle(waits);
  Require(cycle.size() == 2u, "A two-thread cycle");
  Require(cycle[0].tid == 5096u && cycle[0].lock_rva == 0x2F3B8E8ull && cycle[0].owner_tid == 18456u, "5096 -> 18456");
  Require(cycle[1].tid == 18456u && cycle[1].lock_rva == 0x2EFF8E0ull && cycle[1].owner_tid == 5096u, "18456 -> 5096");

  EngineLockDeadlockInfo deadlock{};
  deadlock.detected = true;
  deadlock.module = L"SkyrimSE.exe";
  deadlock.cycle = cycle;
  Require(skydiag::dump_tool::DescribeEngineLockCycle(deadlock, true) ==
            L"thread 5096 waited for SkyrimSE.exe+0x2f3b8e8 (spin lock), held by thread 18456; thread 18456 waited for "
            L"SkyrimSE.exe+0x2eff8e0 (spin lock), held by thread 5096",
    "The cycle in words");
  Require(skydiag::dump_tool::JoinThreadIds(skydiag::dump_tool::EngineLockDeadlockThreads(deadlock)) == L"5096, 18456",
    "Its threads");
  Require(skydiag::dump_tool::IsReportedGameLockWait(waits[2], deadlock), "A waiter with a lock is reported");
}

// Only the lock function's own frame is read: a value further up the stack
// (a caller's stale pointer to a lock it let go, now held by another waiter)
// adds no wait, and without the frame's end only the registers are read.
void TestNearbyLockObject()
{
  using namespace skydiag::dump_tool;
  EngineLockDeadlockInfo::Link link{};
  link.tid = 10;
  link.owner_tid = 20;
  link.lock_address = 0x5018;
  const auto thread = [](std::uint32_t tid, std::uint64_t address, const wchar_t* type) {
    FreezeThreadObjects t{};
    t.tid = tid;
    DumpObject obj{};
    obj.address = address;
    obj.type_name = type;
    t.objects.push_back(obj);
    return t;
  };
  const auto owner = thread(20, 0x5000, L"BaseExtraList");
  const auto waiter = thread(10, 0x5000, L"BaseExtraList");
  const auto bystander = thread(30, 0x5010, L"Unrelated");
  auto match = FindNearbyLockObject(link, { bystander, waiter, owner });
  Require(match.type == L"BaseExtraList" && match.offset == 0x18 && match.seen_by_owner && match.seen_by_waiter,
    "only endpoints of this link identify a nearby object");
  match = FindNearbyLockObject(link, { owner, thread(10, 0x5000, L"DifferentType") });
  Require(match.type.empty() && match.ambiguous, "conflicting types at the same address remain unresolved");
  Require(FindNearbyLockObject(link, { bystander, thread(10, 0x4917, L"Far"), thread(20, 0x5020, L"After") }).type.empty(),
    "neither a bystander nor an out-of-range address identifies the object");
  link.lock_rva = 42;
  Require(FindNearbyLockObject(link, { owner }).type.empty(), "static lock has no inferred heap object");
}

void TestOnlyTheLockFunctionsFrame()
{
  Memory memory;
  memory.words = { { kLockA, { 5096u, 1u } }, { kLockB, { 18456u, 1u } } };
  auto a = Sleeper(5096, { 0x132C5A, 0x6D9750 }, { { L"RSP+88", kLockB } });
  a.roots.emplace_back(L"RSP+400", kLockB);  // beyond the frame end: ignored either way
  auto b = Sleeper(18456, { 0x132C5A, 0x296C3D }, {});
  b.roots.emplace_back(L"RSP+400", kLockA);  // a caller's stale pointer
  auto waits = FindGameLockWaits({ a, b }, Image(), memory, kDumpTids);
  Require(waits.size() == 2u && waits[0].candidates.size() == 1u && waits[1].candidates.empty(),
    "A value above the lock function's frame is no wait");
  Require(FindEngineLockCycle(waits).empty(), "No cycle from a caller's stale pointer");

  // No slot with the return address into the caller: registers only.
  auto noEnd = Sleeper(18456, { 0x132C5A }, { { L"RSP+40", kLockA } });
  noEnd.roots.emplace_back(L"RBX", kLockA);
  noEnd.roots.insert(noEnd.roots.begin(), { L"R12", kLockA });
  waits = FindGameLockWaits({ noEnd }, Image(), memory, kDumpTids);
  Require(waits.size() == 1u && waits[0].candidates.size() == 1u && waits[0].candidates[0].location == L"R12",
    "Without the frame end, registers only");
}

void TestNoCycle()
{
  Memory memory;
  memory.words = { { kLockA, { 5096u, 1u } }, { kLockB, { 18456u, 1u } } };
  // A single waiter: 5096 waits on LockB held by 18456, which is not waiting.
  {
    const auto waits = FindGameLockWaits({ Sleeper(5096, { 0x132C5A }, { { L"RBX", kLockB } }) }, Image(), memory,
      kDumpTids);
    Require(waits.size() == 1u && waits[0].candidates.size() == 1u && !waits[0].candidates[0].owner_waiting,
      "One waiter, owner running");
    Require(FindEngineLockCycle(waits).empty(), "No cycle from one waiter");
  }
  // Two waiters on locks whose owners only wait on each other in one direction.
  {
    const auto waits = FindGameLockWaits({
      Sleeper(5096, { 0x132C5A }, { { L"RBX", kLockB } }),
      Sleeper(18456, { 0x132C5A }, { { L"RBX", 0x842F8FF5B0ull } }),
    }, Image(), memory, kDumpTids);
    Require(waits[0].candidates[0].owner_waiting && FindEngineLockCycle(waits).empty(), "A chain is no cycle");
  }
  // A stale pointer: the lock it points at is free now.
  {
    Memory freed;
    freed.words = { { kLockA, { 0u, 0u } }, { kLockB, { 18456u, 0u } } };
    const auto waits = FindGameLockWaits({
      Sleeper(5096, { 0x132C5A }, { { L"RBX", kLockB } }),
      Sleeper(18456, { 0x132C5A }, { { L"RBX", kLockA } }),
    }, Image(), freed, kDumpTids);
    Require(waits[0].candidates.empty() && waits[1].candidates.empty() && FindEngineLockCycle(waits).empty(),
      "Free locks are no candidates");
  }
  // A lock the thread holds itself (BSSpinLock is recursive) and an owner
  // that is not a thread of the dump.
  {
    Memory own;
    own.words = { { kLockA, { 5096u, 2u } }, { kLockB, { 4242u, 1u } } };
    const auto waits = FindGameLockWaits({ Sleeper(5096, { 0x132C5A }, { { L"RBX", kLockA }, { L"RDI", kLockB } }) },
      Image(), own, kDumpTids);
    Require(waits[0].candidates.empty(), "Self-held and unknown owners are no candidates");
  }
  // The read/write lock held for read by the waiting thread itself (the
  // cell-load self-deadlock) names no owner: no generic cycle.
  {
    Memory read;
    read.words = { { kRwLock, { 0u, 1u } } };
    const auto waits = FindGameLockWaits({ Sleeper(42, { 0xC073AB, 0x6D356B }, { { L"RBX", kRwLock } }) }, Image(),
      read, { 42u });
    Require(waits.size() == 1u && waits[0].candidates.empty() && FindEngineLockCycle(waits).empty(),
      "Read-held: the signature's to judge");
    EngineLockDeadlockInfo none{};
    Require(!skydiag::dump_tool::IsReportedGameLockWait(waits[0], none), "Nothing to report without a candidate");
    EngineLockDeadlockInfo known{};
    known.detected = true;
    known.pattern_tids = { 42u };
    Require(skydiag::dump_tool::IsReportedGameLockWait(waits[0], known), "A known pattern's thread is reported");
  }
  // Without the game's data in the dump (older dumps), no candidates at all.
  {
    auto image = Image();
    image.writable.clear();
    const auto waits = FindGameLockWaits({ Sleeper(5096, { 0x132C5A }, { { L"RBX", kLockB } }) }, image, memory,
      kDumpTids);
    Require(waits.size() == 1u && waits[0].candidates.empty(), "No writable data, no locks");
  }
}

void TestOnlyDelayWaitsUnderGameCode()
{
  Memory memory;
  memory.words = { { kLockB, { 18456u, 1u } } };
  // A plugin's own sleep, a sync wait in the engine and a running thread are
  // not engine lock waits.
  auto plugin = Sleeper(1, {}, { { L"RBX", kLockB } });
  ModalStackFrame pluginFrame{};
  pluginFrame.has_module = true;
  pluginFrame.module_filename = L"SomePlugin.dll";
  plugin.top_frames.push_back(pluginFrame);
  plugin.frames.push_back(GameFrameRef{ L"SomePlugin.dll", 0x1234 });
  auto sync = Sleeper(2, { 0x5765FF }, { { L"RBX", kLockB } });
  sync.top_frames[0] = System(L"ntdll.dll", L"NtWaitForSingleObject", 0x14);
  sync.top_frames[1] = System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xAF);
  sync.top_frames[2] = System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xAF);
  GameLockThreadInput running{};
  running.tid = 3;
  running.top_frames = { Exe() };
  running.frames = { { L"SkyrimSE.exe", 0xD17465 } };
  running.roots = { { L"RBX", kLockB } };
  const auto waits = FindGameLockWaits({ plugin, sync, running }, Image(), memory, { 1u, 2u, 3u, 18456u });
  Require(waits.empty(), "Only sleeps called by the game executable");
}

void TestThreeThreadCycleAndDeterminism()
{
  const std::uint64_t lockC = kBase + 0x2F40000ull;
  Memory memory;
  memory.words = { { kLockA, { 1u, 1u } }, { kLockB, { 2u, 1u } }, { lockC, { 3u, 1u } } };
  // 1 waits on B (held by 2), 2 on C (held by 3), 3 on A (held by 1); thread
  // 4 waits on A too but is outside the cycle.
  const std::vector<GameLockThreadInput> threads = {
    Sleeper(4, { 0x132C5A }, { { L"RBX", kLockA } }),
    Sleeper(1, { 0x132C5A }, { { L"RBX", kLockB } }),
    Sleeper(2, { 0x132C5A }, { { L"RBX", lockC } }),
    Sleeper(3, { 0x132C5A }, { { L"RBX", kLockA } }),
  };
  const auto waits = FindGameLockWaits(threads, Image(), memory, { 1u, 2u, 3u, 4u });
  const auto cycle = FindEngineLockCycle(waits);
  Require(cycle.size() == 3u, "Three-thread cycle");
  Require(cycle[0].tid == 1u && cycle[1].tid == 2u && cycle[2].tid == 3u && cycle[2].owner_tid == 1u,
    "From the first thread in it, in order");
}

void TestHeapWindowSelection()
{
  const std::array<locks::Window, 1> writable{ { { 0x9000, 0x40 } } };
  locks::HeapLockWindows windows(writable);
  locks::HeapRegionCache pages([](std::uint64_t address) -> std::optional<locks::HeapRegion> {
    const auto base = address & ~0xFFFull;
    return locks::HeapRegion{ { base, base + 0x1000 }, base, base != 0x6000, base == 0x8000 };
  });
  const auto timeRemaining = [] { return true; };
  const std::array<std::uint64_t, 11> values{
    0x1004, 0x1008, 0x101C, 0x1020, 0x1024, 0x1031, 0x7004, 0x8004, 0x6004, 0x903C, 0x9000 };
  windows.AddThread(values, 0x7000, pages, timeRemaining);
  Require(windows.Windows().size() == 2u, "Only two distinct heap windows");
  Require(windows.Windows()[0].base == 0x1000 && windows.Windows()[0].size == 16u, "Aligned 16-byte window");
  Require(windows.Windows()[1].base == 0x1010 && windows.Windows()[1].size == 32u, "A split lock takes 32 bytes");
  Require(pages.Queries() == 4u, "Query one time per region, skipping unaligned and writable overlap");
  windows.AddThread(values, 0x7000, pages, timeRemaining);
  Require(pages.Queries() == 4u && windows.Windows().size() == 2u, "Deduplicate across threads");

  locks::HeapLockWindows many(std::span<const locks::Window>{});
  for (std::uint64_t thread = 0; thread < 9; ++thread) {
    std::vector<std::uint64_t> addresses;
    for (std::uint64_t i = 0; i < 40; ++i) {
      addresses.push_back(0x100000 + thread * 0x1000 + i * 0x20 + 0xC);
    }
    many.AddThread(addresses, 0, pages, timeRemaining);
    if (thread == 0) {
      Require(many.Windows().size() == 32u, "Per-thread cap");
    }
  }
  std::size_t size = 0;
  for (const auto& window : many.Windows()) {
    size += window.size;
  }
  Require(many.Windows().size() == 256u && size == 8192u && many.BudgetReached(), "Total window and byte caps");

  std::size_t queries = 0;
  locks::HeapRegionCache full([&](std::uint64_t address) -> std::optional<locks::HeapRegion> {
    ++queries;
    return locks::HeapRegion{ { address, address + 0x1000 }, address, false, false };
  });
  for (std::uint64_t i = 0; i <= locks::kMaxHeapQueries; ++i) {
    full.Find(0x200000 + 0x1000 * i);
  }
  Require(full.BudgetReached() && queries == 1024u && full.Queries() == queries && full.Find(0x200010),
    "Query cap, with the cache still usable");
}

void TestHeapWindowPerThreadCapDoesNotSetBudgetReached()
{
  locks::HeapLockWindows windows(std::span<const locks::Window>{});
  locks::HeapRegionCache pages([](std::uint64_t) -> std::optional<locks::HeapRegion> {
    return locks::HeapRegion{ { 0x1000, 0x2000 }, 0x1000, true, false };
  });
  std::array<std::uint64_t, locks::kMaxHeapWindowsPerThread + 1> values{};
  for (std::size_t i = 0; i < values.size(); ++i) {
    values[i] = 0x1000 + i * locks::kHeapWindowBytes;
  }
  const auto timeRemaining = [] { return true; };
  windows.AddThread(values, 0x3000, pages, timeRemaining);
  Require(windows.Windows().size() == locks::kMaxHeapWindowsPerThread && !windows.BudgetReached(),
    "A per-thread heap cap does not exhaust the global budget");
  windows.AddThread(std::span{ values }.last(1), 0x3000, pages, timeRemaining);
  Require(windows.Windows().size() == values.size() && !windows.BudgetReached(),
    "The next thread can still contribute a heap window");
}

void TestHeapWindowDeadline()
{
  const std::array<std::uint64_t, 1> values{ 0x2000 };
  bool timeRemaining = true;
  locks::HeapRegionCache pages([&](std::uint64_t) -> std::optional<locks::HeapRegion> {
    timeRemaining = false;  // the query finishes after the deadline
    return locks::HeapRegion{ { 0x2000, 0x3000 }, 0x2000, true, false };
  });
  locks::HeapLockWindows windows(std::span<const locks::Window>{});
  windows.AddThread(values, 0x4000, pages, [&] { return timeRemaining; });
  Require(pages.Queries() == 1u && windows.Windows().empty() && windows.BudgetReached(),
    "A region query that finishes after the deadline cannot add a heap window");
}

void TestHeapWindowDeadlineBetweenRegions()
{
  const std::array<std::uint64_t, 1> values{ 0x200C };
  bool timeRemaining = true;
  locks::HeapRegionCache pages([&](std::uint64_t) -> std::optional<locks::HeapRegion> {
    timeRemaining = false;
    return locks::HeapRegion{ { 0x2000, 0x2010 }, 0x2000, true, false };
  });
  locks::HeapLockWindows windows(std::span<const locks::Window>{});
  windows.AddThread(values, 0x4000, pages, [&] { return timeRemaining; });
  Require(pages.Queries() == 1u && windows.Windows().empty() && windows.BudgetReached(),
    "A deadline that prevents checking the next region skips the window");
}

using namespace skydiag::dump_tool;

constexpr std::uint64_t kHeapRead = 0x250000020ull;
constexpr std::uint64_t kHeapWrite = 0x250000100ull;
constexpr std::uint64_t kReadFn = 0x2000;
constexpr std::uint64_t kWriteFn = 0x2100;
constexpr std::uint64_t kScopeFn = 0x2200;
constexpr std::uint64_t kUnlistedFn = 0x2300;
constexpr std::size_t kScopeAcquire = 1;
constexpr std::uint64_t kScopeReturn = 7;
constexpr std::array<std::uint64_t, 4> kFunctionOffsets{ kReadFn, kWriteFn, kScopeFn, kUnlistedFn };

GameLockThreadInput VerifiedSleeper(
  std::uint32_t tid, std::uint64_t site, std::uint64_t waited, std::uint64_t readHeld = 0)
{
  std::vector<std::uint64_t> frames{ site, 0x3000 + tid };
  if (readHeld != 0) {
    frames.push_back(kScopeFn + kScopeReturn);
  }
  auto input = Sleeper(tid, std::move(frames), {});
  for (const auto& frame : input.top_frames) {
    input.frame_registers.push_back({ true, frame.pc, 0, {} });
  }
  input.frame_registers[3].regs[3] = waited;
  if (readHeld != 0) {
    input.frame_registers.back().regs[0] = readHeld;
  }
  return input;
}

struct ConfirmedWaitFixture
{
  std::array<std::array<std::uint8_t, 8>, 4> code{ {
    { 0x01, 0x02, 0x03, 0x04 },
    { 0x21, 0x22, 0x23, 0x24 },
    { 0x90, 0xE8, 0, 0, 0, 0, 0x90, 0x90 },
    { 0xA1, 0xA2, 0xA3, 0xA4 },
  } };
  std::array<VerifiedLockFunction, 3> table{
    { { VerifiedLockFunctionKind::kLockRead, 100, code[0].size(), Fnv1a64(code[0].data(), code[0].size()), 3, 2 },
      { VerifiedLockFunctionKind::kLockWrite, 101, code[1].size(), Fnv1a64(code[1].data(), code[1].size()), 3, 2 },
      { VerifiedLockFunctionKind::kReadScope, 102, code[2].size(), 0, 0, kScopeReturn, kScopeAcquire } } };
  std::array<std::size_t, 4> sizes{ code[0].size(), code[1].size(), code[2].size(), code[3].size() };
  std::array<int, 4> codeReads{};
  Memory words{ { { kHeapRead, { 0, 1 } }, { kHeapWrite, { 10, 0x80000001 } } } };
  std::vector<GameLockThreadInput> threads{
    VerifiedSleeper(10, kWriteFn + 2, kHeapRead),
    VerifiedSleeper(20, kReadFn + 2, kHeapWrite, kHeapRead),
    VerifiedSleeper(30, kReadFn + 2, kHeapWrite),
  };
  std::vector<std::uint32_t> tids{ 10, 20, 30 };

  ConfirmedWaitFixture() { SetScopeCallTarget(kReadFn); }

  void SetScopeCallTarget(std::uint64_t target)
  {
    const auto displacement = static_cast<std::int32_t>(target) - static_cast<std::int32_t>(kScopeFn + kScopeAcquire + 5);
    std::memcpy(code[2].data() + kScopeAcquire + 1, &displacement, sizeof(displacement));
    table[2].fnv1a64 = Fnv1a64(code[2].data(), code[2].size());
  }

  GameLockImage Image()
  {
    GameLockImage image{};
    image.module = L"SkyrimSE.exe";
    image.base = kBase;
    image.end = kDataEnd;
    image.function_range = [this](std::uint64_t pc) -> std::optional<locks::AddressRange> {
      for (std::size_t i = 0; i < kFunctionOffsets.size(); ++i) {
        const auto start = kBase + kFunctionOffsets[i];
        if (start <= pc && pc < start + sizes[i]) {
          return locks::AddressRange{ start, start + sizes[i] };
        }
      }
      return std::nullopt;
    };
    image.function_id = [this](std::uint64_t start) -> std::optional<std::uint64_t> {
      for (std::size_t i = 0; i < table.size(); ++i) {
        if (start == kBase + kFunctionOffsets[i]) {
          return table[i].id;
        }
      }
      return std::nullopt;
    };
    return image;
  }

  DumpMemoryReader Reader()
  {
    return [this](std::uint64_t address, void* dst, std::size_t size) {
      for (std::size_t i = 0; i < kFunctionOffsets.size(); ++i) {
        if (address == kBase + kFunctionOffsets[i] && size == code[i].size()) {
          ++codeReads[i];
          std::memcpy(dst, code[i].data(), size);
          return true;
        }
      }
      return words(address, dst, size);
    };
  }

  std::vector<GameLockWaitThread> Waits()
  {
    auto image = Image();
    auto read = Reader();
    GameLockFunctionMatcher match(image, read, table);
    return FindConfirmedGameLockWaits(threads, image, match, read, tids);
  }
};

void TestMissingInnermostUnwind()
{
  ConfirmedWaitFixture fixture;
  // A return address guessed from the innermost frame leaves the outer PC
  // plausible, but the register was never restored.
  auto& waitFrame = fixture.threads[0].frame_registers[3];
  bool trusted = CallerRegistersTrusted(true, false);
  trusted = CallerRegistersTrusted(trusted, true);
  trusted = CallerRegistersTrusted(trusted, true);
  waitFrame.valid = FrameRegistersValid(waitFrame.pc, waitFrame.pc, trusted);
  Require(!FindConfirmedEngineLockCycle(fixture.Waits()).detected,
    "Missing innermost unwind data cannot supply a confirmed wait");
}

void TestReadScopeAcquisition()
{
  const auto requireNoReader = [](auto change, const char* message) {
    ConfirmedWaitFixture fixture;
    // Both sides still have verified wait functions even if the separate
    // acquisition body changes, so the scope proof decides the cycle.
    fixture.threads[1] = VerifiedSleeper(20, kWriteFn + 2, kHeapWrite, kHeapRead);
    Require(FindConfirmedEngineLockCycle(fixture.Waits()).detected, "An intact acquisition closes the control cycle");
    change(fixture);
    const auto waits = fixture.Waits();
    Require(waits.size() >= 2u && waits[0].tid == 10u && waits[1].tid == 20u, "The two verified wait sites are intact");
    Require(waits[0].confirmed_candidates.empty() && !FindConfirmedEngineLockCycle(waits).detected, message);
  };
  requireNoReader([](auto& fixture) { fixture.code[0][0] ^= 0xFF; },
    "A changed acquisition body cannot prove read ownership");
  requireNoReader([](auto& fixture) { fixture.SetScopeCallTarget(kReadFn + 1); },
    "An acquisition call into the middle of a verified function cannot prove read ownership");
  requireNoReader([](auto& fixture) { fixture.SetScopeCallTarget(kUnlistedFn); },
    "A call to an unlisted acquisition function cannot prove read ownership");
}

void TestKoreanNumericBatchim()
{
  constexpr std::array<bool, 10> digits{ true, true, false, true, false, false, true, true, true, false };
  for (std::size_t digit = 0; digit < digits.size(); ++digit) {
    Require(KoreanNumericHasBatchim(static_cast<wchar_t>(L'0' + digit)) == digits[digit],
      "Korean final consonant for each digit");
  }
  for (const auto letter : std::wstring_view(L"abcdefABCDEF")) {
    Require(!KoreanNumericHasBatchim(letter), "Korean final consonant for hex letters");
  }
}

void TestConfirmedCycle()
{
  constexpr std::uint8_t hello[]{ 'h', 'e', 'l', 'l', 'o' };
  Require(Fnv1a64(hello, sizeof(hello)) == 0xA430D84680AABD0Bull, "FNV-1a 64 for hello");
  Require(CallerRegistersTrusted(true, true), "An inner function table preserves register trust");
  const bool innerTrusted = CallerRegistersTrusted(true, false);
  Require(!FrameRegistersValid(7, 7, innerTrusted) && !CallerRegistersTrusted(innerTrusted, true),
    "A missing inner function table invalidates outer registers");
  Require(!FrameRegistersValid(7, 9, true), "The context's RIP must match the frame PC");

  ConfirmedWaitFixture fixture;
  const auto waits = fixture.Waits();
  Require(waits.size() == 3u && waits[0].wait_lock.known && waits[0].wait_lock.register_name == "RDI" &&
            waits[0].wait_lock.state == "read" && waits[0].wait_lock.caller.offset == 0x300A,
    "A confirmed heap wait uses the recovered register and its caller");
  const auto deadlock = FindConfirmedEngineLockCycle(waits);
  Require(deadlock.detected && deadlock.kind == "confirmed_cycle" && deadlock.cycle.size() == 2u &&
            deadlock.participants == std::vector<std::uint32_t>{ 10, 20 } && deadlock.bystanders.size() == 1u,
    "Two participants and one bystander");
  const auto& first = deadlock.cycle[0];
  Require(first.tid == 10u && first.owner_tid == 20u && first.held_as == "read" && first.evidence == "read_scope" &&
            first.lock_address == kHeapRead && !first.lock_rva && first.holder_frame &&
            first.holder_frame->id == 102 && first.holder_frame->id_offset == kScopeReturn,
    "Read ownership comes from the scope frame");
  const auto& second = deadlock.cycle[1];
  Require(second.tid == 20u && second.owner_tid == 10u && second.held_as == "write" && second.evidence == "lock_word" &&
            second.lock_address == kHeapWrite && !second.holder_frame,
    "Write ownership comes from the lock word");
  Require(deadlock.bystanders[0].tid == 30u && deadlock.bystanders[0].lock_address == kHeapWrite &&
            deadlock.bystanders[0].wants == "read",
    "The third thread waits for the writer outside the cycle");
  Require(fixture.codeReads == std::array{ 1, 1, 1, 0 }, "One hash per function start");

  auto bucket = deadlock;
  bucket.module = L"SkyrimSE.exe";
  bucket.cycle[1].caller.module = L"Example.dll";
  const auto key = ComputeHangBucketKey("v=1|kind=engine_lock_deadlock|locks=heap:example.dll+0x3014,heap:skyrimse.exe+0x300a");
  Require(ComputeConfirmedEngineLockBucketKey(bucket) == key, "Heap buckets use the normalized call sites");
  bucket.cycle[0].lock_address += 0x100000;
  std::reverse(bucket.cycle.begin(), bucket.cycle.end());
  Require(ComputeConfirmedEngineLockBucketKey(bucket) == key, "Heap addresses and ordering do not change the bucket");
  bucket.cycle[0].lock_rva = 0x5050;
  Require(ComputeConfirmedEngineLockBucketKey(bucket) == ComputeHangBucketKey(
            "v=1|kind=engine_lock_deadlock|locks=heap:skyrimse.exe+0x300a,skyrimse.exe+0x5050"),
    "An image lock retains its executable RVA");
}

void TestConfirmedCycleEnumerationOrder()
{
  ConfirmedWaitFixture fixture;
  auto waits = fixture.Waits();
  auto secondReader = waits[1];
  secondReader.tid = 40;
  secondReader.wait_lock.caller.offset = 0x3028;
  auto secondReadEdge = waits[0].confirmed_candidates.front();
  secondReadEdge.owner_tid = secondReader.tid;
  waits[0].confirmed_candidates.push_back(secondReadEdge);
  waits.push_back(std::move(secondReader));

  const auto check = [](const auto& input) {
    auto deadlock = FindConfirmedEngineLockCycle(input);
    Require(deadlock.kind == "confirmed_cycle" && deadlock.cycle.size() == 2u &&
              deadlock.cycle[0].tid == 10u && deadlock.cycle[0].owner_tid == 20u &&
              deadlock.cycle[1].tid == 20u && deadlock.cycle[1].owner_tid == 10u &&
              deadlock.participants == std::vector<std::uint32_t>{ 10, 20, 40 },
      "Thread and edge enumeration order must not change the reported cycle or participants");
    Require(ComputeConfirmedEngineLockBucketKey(deadlock) == ComputeHangBucketKey(
              "v=1|kind=engine_lock_deadlock|locks=heap:skyrimse.exe+0x300a,heap:skyrimse.exe+0x3014"),
      "The canonical cycle retains the expected caller-based bucket");
  };
  check(waits);
  std::reverse(waits[0].confirmed_candidates.begin(), waits[0].confirmed_candidates.end());
  std::reverse(waits.begin(), waits.end());
  check(waits);
}

void TestConfirmedCycleAfterLargeBranch()
{
  ConfirmedWaitFixture fixture;
  auto waits = fixture.Waits();
  auto branchEdge = waits[0].confirmed_candidates.front();
  branchEdge.owner_tid = 11;
  auto& edges = waits[0].confirmed_candidates;
  edges.insert(edges.begin(), branchEdge);
  GameLockWaitThread branch{};
  branch.tid = 11;
  branchEdge.owner_tid = 100;
  branch.confirmed_candidates.push_back(branchEdge);
  waits.push_back(std::move(branch));

  // Two vertices per layer share the rest of the acyclic branch.
  // Enumerating its paths would take at least 2^47 visits to the final layer.
  constexpr std::uint32_t lastLayer = 194;
  for (std::uint32_t tid = 100; tid <= lastLayer + 1; ++tid) {
    GameLockWaitThread wait{};
    wait.tid = tid;
    if (tid < lastLayer) {
      const auto nextLayer = tid - tid % 2 + 2;
      branchEdge.owner_tid = nextLayer;
      wait.confirmed_candidates.push_back(branchEdge);
      branchEdge.owner_tid = nextLayer + 1;
      wait.confirmed_candidates.push_back(branchEdge);
    }
    waits.push_back(std::move(wait));
  }
  const auto started = std::chrono::steady_clock::now();
  const auto deadlock = FindConfirmedEngineLockCycle(waits);
  Require(deadlock.kind == "confirmed_cycle" && deadlock.participants == std::vector<std::uint32_t>{ 10, 20 },
    "An acyclic branch with shared successors cannot exhaust the search before a proven cycle");
  Require(std::chrono::steady_clock::now() - started < std::chrono::seconds(5),
    "The large branch completes within the test's time bound");
}

void TestVerifiedReadHolderIdWithoutAddressLibrary()
{
  ConfirmedWaitFixture fixture;
  fixture.table[2].id = kVerifiedLockFunctions[2].id;
  auto image = fixture.Image();
  auto read = fixture.Reader();
  const auto findHolderId = [&] {
    GameLockFunctionMatcher functions(image, read, fixture.table);
    const auto waits = FindConfirmedGameLockWaits(fixture.threads, image, functions, read, fixture.tids);
    const auto deadlock = FindConfirmedEngineLockCycle(waits);
    Require(deadlock.cycle.size() == 2u && deadlock.cycle[0].holder_frame.has_value(),
      "The verified read scope supplies a holder frame");
    return deadlock.cycle[0].holder_frame->id;
  };

  const auto libraryId = findHolderId();
  Require(libraryId == 12720u, "The Address Library fixture resolves the verified ID");
  image.function_id = {};
  Require(findHolderId() == libraryId, "The verified ID is present without Address Library");
  image.function_id = [](std::uint64_t) -> std::optional<std::uint64_t> { return std::nullopt; };
  Require(findHolderId() == libraryId, "The verified ID is present after an Address Library lookup miss");
}

void TestUnconfirmedCycles()
{
  const auto requireNoCycle = [](auto alter, const char* message) {
    ConfirmedWaitFixture fixture;
    alter(fixture);
    Require(!FindConfirmedEngineLockCycle(fixture.Waits()).detected, message);
  };
  requireNoCycle([](auto& f) { ++f.table[1].fnv1a64; }, "Hash mismatch");
  requireNoCycle([](auto& f) { ++f.sizes[1]; }, "Size mismatch");
  requireNoCycle([](auto& f) { ++f.table[1].return_offset; }, "Return offset mismatch");
  requireNoCycle([](auto& f) { f.threads[0].frame_registers[3].valid = false; }, "Wait register invalid");
  requireNoCycle([](auto& f) { f.threads[1].frame_registers.back().valid = false; }, "Scope register invalid");
  requireNoCycle([](auto& f) { f.words.words.erase(kHeapWrite); }, "Lock word missing");
  requireNoCycle([](auto& f) { f.words.words[kHeapWrite].first = 0; }, "Missing writer after setting the write flag");
  requireNoCycle([](auto& f) { f.threads[2] = VerifiedSleeper(30, kReadFn + 2, kHeapWrite, kHeapRead); },
    "Two proved readers with count one invalidate the claim");
  requireNoCycle([](auto& f) { f.threads[0] = VerifiedSleeper(10, kReadFn + 2, kHeapRead); },
    "A reader cannot wait on a read-held lock");
  requireNoCycle([](auto& f) {
    f.threads[0] = VerifiedSleeper(10, kWriteFn + 2, kHeapRead, kHeapRead);
    f.words.words[kHeapRead].second = 2;
  }, "Self read ownership suppresses all edges for that wait");
  requireNoCycle([](auto& f) { f.threads.erase(f.threads.begin()); }, "The writer is not waiting");
  requireNoCycle([](auto& f) { f.words.words[kHeapWrite].first = 20; }, "Self write ownership has no edge");
  requireNoCycle([](auto& f) { f.words.words[kHeapWrite] = { 0, 0 }; }, "A free lock has no edge");

  ConfirmedWaitFixture fixture;
  fixture.words.words[kHeapWrite] = { 0, 0 };
  auto waits = fixture.Waits();
  waits[1].candidates = { { L"RBX", kLockA - kBase, "spin", 10, 1, true } };
  Require(FindEngineLockCycle(waits).empty() && !FindConfirmedEngineLockCycle(waits).detected,
    "Stack values and confirmed edges never close the same cycle");
}

void TestConfirmedParticipantsAndPrecedence()
{
  ConfirmedWaitFixture fixture;
  fixture.threads.push_back(VerifiedSleeper(40, kReadFn + 2, kHeapWrite + 8));
  fixture.threads.push_back(VerifiedSleeper(50, kReadFn + 2, kHeapWrite + 16));
  fixture.tids.insert(fixture.tids.end(), { 40, 50 });
  fixture.words.words[kHeapWrite + 8] = { 50, 0x80000001 };
  fixture.words.words[kHeapWrite + 16] = { 40, 0x80000001 };
  auto deadlock = FindConfirmedEngineLockCycle(fixture.Waits());
  Require(deadlock.participants == std::vector<std::uint32_t>{ 10, 20, 40, 50 } && deadlock.bystanders.size() == 1u,
    "Both cycles are participants; only the third thread is a bystander");

  fixture.threads[3] = VerifiedSleeper(40, kReadFn + 2, kHeapWrite, kHeapRead);
  fixture.words.words[kHeapRead].second = 2;
  deadlock = FindConfirmedEngineLockCycle(fixture.Waits());
  Require(deadlock.cycle.size() == 2u && deadlock.participants == std::vector<std::uint32_t>{ 10, 20, 40 },
    "Every thread in the strongly connected component participates");

  auto image = fixture.Image();
  image.writable = { { kDataBegin, kDataEnd } };
  fixture.threads[0].roots.emplace_back(L"RBX", kLockA);
  fixture.threads[1].roots.emplace_back(L"RBX", kLockB);
  fixture.words.words[kLockA] = { 20, 1 };
  fixture.words.words[kLockB] = { 10, 1 };
  auto read = fixture.Reader();
  AnalysisResult result{};
  result.game_lock_waits = FindGameLockWaits(fixture.threads, image, read, fixture.tids);
  result.engine_lock_deadlock.cycle = FindEngineLockCycle(result.game_lock_waits);
  Require(result.engine_lock_deadlock.cycle.size() == 2u, "An ADR-0021 cycle is available");
  result.engine_lock_deadlock.kind = "cycle";
  result.engine_lock_deadlock.detected = true;
  const auto counts = fixture.codeReads;
  GameLockFunctionMatcher functions(image, read, fixture.table);
  ApplyConfirmedGameLockWaits(fixture.threads, image, functions, read, fixture.tids, result);
  Require(result.engine_lock_deadlock.kind == "cycle" && result.engine_lock_deadlock.cycle[0].lock_rva == kLockA - kBase &&
            !result.game_lock_waits[0].wait_lock.known && fixture.codeReads == counts,
    "A legacy result wins without running the confirmed graph");
}

void TestConfirmedWaitsWithoutCyclePreserveLegacyWaits()
{
  ConfirmedWaitFixture fixture;
  fixture.words.words[kHeapRead] = { 0, 0 };
  fixture.words.words[kLockA] = { 10, 1 };
  fixture.threads[1].roots.emplace_back(L"RBX", kLockA);
  auto image = fixture.Image();
  image.writable = { { kDataBegin, kDataEnd } };
  const auto read = fixture.Reader();
  const std::vector legacyInputs{ fixture.threads[1] };
  const auto legacy = FindGameLockWaits(legacyInputs, image, read, fixture.tids);
  const auto confirmed = fixture.Waits();
  Require(legacy.size() == 1u && legacy[0].candidates.size() == 1u &&
            confirmed.size() == 3u && !confirmed[1].confirmed_candidates.empty() &&
            !FindConfirmedEngineLockCycle(confirmed).detected,
    "The fixture has a legacy candidate and verified contention without a cycle");

  AnalysisResult result{};
  result.game_lock_waits = legacy;
  GameLockFunctionMatcher functions(image, read, fixture.table);
  ApplyConfirmedGameLockWaits(fixture.threads, image, functions, read, fixture.tids, result);
  const auto& waits = result.game_lock_waits;
  Require(!result.engine_lock_deadlock.detected && waits.size() == legacy.size() &&
            waits[0].tid == legacy[0].tid && !waits[0].lock_only_thread &&
            !waits[0].wait_lock.known && waits[0].confirmed_candidates.empty() &&
            waits[0].candidates.size() == 1u && waits[0].candidates[0].rva == legacy[0].candidates[0].rva,
    "Verified contention without a cycle leaves the legacy waits unchanged");
}

void TestConfirmedCycleAddsOnlyParticipantsAndBystanders()
{
  ConfirmedWaitFixture fixture;
  constexpr auto unrelatedLock = kHeapWrite + 8;
  fixture.threads.push_back(VerifiedSleeper(40, kReadFn + 2, unrelatedLock));
  fixture.tids.insert(fixture.tids.end(), { 40, 50 });
  fixture.words.words[unrelatedLock] = { 50, 0x80000001 };
  const auto confirmed = fixture.Waits();
  Require(confirmed.size() == 4u && confirmed.back().confirmed_candidates.size() == 1u &&
            confirmed.back().confirmed_candidates[0].owner_tid == 50,
    "The unrelated thread has a verified edge to another lock holder");

  auto image = fixture.Image();
  const auto read = fixture.Reader();
  const std::vector legacyInputs{ fixture.threads[0] };
  AnalysisResult result{};
  result.game_lock_waits = FindGameLockWaits(legacyInputs, image, read, fixture.tids);
  GameLockFunctionMatcher functions(image, read, fixture.table);
  ApplyConfirmedGameLockWaits(fixture.threads, image, functions, read, fixture.tids, result);
  const auto& waits = result.game_lock_waits;
  Require(result.engine_lock_deadlock.participants == std::vector<std::uint32_t>{ 10, 20 } &&
            result.engine_lock_deadlock.bystanders.size() == 1u && result.engine_lock_deadlock.bystanders[0].tid == 30,
    "The cycle has two participants and one bystander");
  Require(waits.size() == 3u && waits[0].tid == 10 && waits[1].tid == 20 && waits[2].tid == 30,
    "The unrelated verified wait is not added to the cycle's waits");
  Require(!waits[0].lock_only_thread && waits[0].wait_lock.known && waits[1].lock_only_thread &&
            waits[1].wait_lock.known && waits[2].lock_only_thread && waits[2].wait_lock.known,
    "A participant is merged into a legacy wait and the other participant and bystander are added");
}

}  // namespace

int main()
{
  try {
    TestNearbyLockObject();
    TestOnlyTheLockFunctionsFrame();
    TestWritableSections();
    TestSelectWindows();
    TestDecodeLocks();
    TestAbbaCycle();
    TestNoCycle();
    TestOnlyDelayWaitsUnderGameCode();
    TestThreeThreadCycleAndDeterminism();
    TestHeapWindowSelection();
    TestHeapWindowDeadline();
    TestKoreanNumericBatchim();
    TestConfirmedCycle();
    TestConfirmedCycleEnumerationOrder();
    TestConfirmedCycleAfterLargeBranch();
    TestVerifiedReadHolderIdWithoutAddressLibrary();
    TestMissingInnermostUnwind();
    TestReadScopeAcquisition();
    TestUnconfirmedCycles();
    TestConfirmedParticipantsAndPrecedence();
    TestConfirmedWaitsWithoutCyclePreserveLegacyWaits();
    TestConfirmedCycleAddsOnlyParticipantsAndBystanders();
    TestHeapWindowPerThreadCapDoesNotSetBudgetReached();
    TestHeapWindowDeadlineBetweenRegions();
  } catch (const std::exception&) {
    return 1;
  }
  return 0;
}
