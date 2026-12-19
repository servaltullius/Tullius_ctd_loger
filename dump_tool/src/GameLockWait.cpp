#include "GameLockWait.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "MainThreadWait.h"
#include "SkyrimDiagHash.h"

namespace skydiag::dump_tool {
namespace {

using skydiag::game_locks::DecodeHeldLock;
using skydiag::game_locks::HeldKind;
using skydiag::game_locks::PointsIntoWritable;

// The frame that called the sleep: the first one that is neither Windows nor
// the graphics stack (as ClassifyMainThreadWait finds it).
std::optional<std::size_t> WaitSiteIndex(const std::vector<ModalStackFrame>& frames)
{
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto& frame = frames[i];
    if (!frame.has_module) {
      return std::nullopt;
    }
    if (!frame.is_system && !IsGraphicsStackFrame(frame)) {
      return frame.is_game_exe ? std::optional<std::size_t>(i) : std::nullopt;
    }
  }
  return std::nullopt;
}

GameLockWaitThread MakeWait(const GameLockThreadInput& thread, std::size_t site)
{
  GameLockWaitThread entry{};
  entry.tid = thread.tid;
  entry.is_main_thread = thread.is_main_thread;
  const std::size_t end = std::min(thread.frames.size(), site + kGameLockFrames);
  entry.frames.assign(thread.frames.begin() + static_cast<std::ptrdiff_t>(site),
    thread.frames.begin() + static_cast<std::ptrdiff_t>(end));
  entry.wait_module = entry.frames.front().module;
  entry.wait_offset = entry.frames.front().offset;
  return entry;
}

std::wstring LockHex(std::uint64_t value)
{
  wchar_t text[32]{};
  std::swprintf(text, std::size(text), L"0x%llx", static_cast<unsigned long long>(value));
  return text;
}

std::optional<std::uint64_t> ReadScopeAcquireTarget(
  std::span<const std::uint8_t> code, std::uint64_t functionStart, std::size_t callOffset)
{
  constexpr std::size_t kCallBytes = 5;
  if (callOffset > code.size() || code.size() - callOffset < kCallBytes || code[callOffset] != 0xE8) {
    return std::nullopt;
  }
  std::int32_t displacement = 0;
  std::memcpy(&displacement, code.data() + callOffset + 1, sizeof(displacement));
  const auto next = functionStart + callOffset + kCallBytes;
  const auto target = next + static_cast<std::uint64_t>(displacement);
  if ((displacement < 0 && target > next) || (displacement > 0 && target < next)) {
    return std::nullopt;
  }
  return target;
}

}  // namespace

std::wstring GameFrameText(const GameFrameRef& frame)
{
  wchar_t offset[32]{};
  std::swprintf(offset, sizeof(offset) / sizeof(offset[0]), L"+0x%llx", static_cast<unsigned long long>(frame.offset));
  return (frame.module.empty() ? std::wstring(L"?") : frame.module) + offset;
}

std::vector<std::uint32_t> EngineLockDeadlockThreads(const EngineLockDeadlockInfo& deadlock)
{
  if (deadlock.kind == "confirmed_cycle") {
    return deadlock.participants;
  }
  if (deadlock.cycle.empty()) {
    return deadlock.pattern_tids;
  }
  std::vector<std::uint32_t> tids;
  tids.reserve(deadlock.cycle.size());
  for (const auto& link : deadlock.cycle) {
    tids.push_back(link.tid);
  }
  return tids;
}

bool IsReportedGameLockWait(const GameLockWaitThread& wait, const EngineLockDeadlockInfo& deadlock)
{
  if (!wait.candidates.empty() || !wait.confirmed_candidates.empty()) {
    return true;
  }
  if (!deadlock.detected) {
    return false;
  }
  const auto tids = EngineLockDeadlockThreads(deadlock);
  return std::find(tids.begin(), tids.end(), wait.tid) != tids.end();
}

std::wstring JoinThreadIds(const std::vector<std::uint32_t>& tids)
{
  std::wstring out;
  for (const auto tid : tids) {
    out += (out.empty() ? L"" : L", ") + std::to_wstring(tid);
  }
  return out;
}

std::wstring DescribeEngineLockKind(const std::string& kind, bool en)
{
  if (kind == "rw_write") {
    return en ? L"read/write lock held for write" : L"쓰기로 잡힌 읽기/쓰기 잠금";
  }
  if (kind == "rw_read") {
    return en ? L"read/write lock held for read" : L"읽기로 잡힌 읽기/쓰기 잠금";
  }
  return en ? L"spin lock" : L"스핀 잠금";
}

std::wstring DescribeEngineLockCycle(const EngineLockDeadlockInfo& deadlock, bool en)
{
  std::wstring out;
  for (const auto& link : deadlock.cycle) {
    const std::wstring lock = GameFrameText(GameFrameRef{ deadlock.module, link.lock_rva.value_or(0) });
    const std::wstring kind = DescribeEngineLockKind(link.kind, en);
    if (!out.empty()) {
      out += en ? L"; " : L", ";
    }
    out += en
      ? (L"thread " + std::to_wstring(link.tid) + L" waited for " + lock + L" (" + kind + L"), held by thread " +
          std::to_wstring(link.owner_tid))
      : (L"스레드 " + std::to_wstring(link.tid) + L"은(는) 스레드 " + std::to_wstring(link.owner_tid) + L"이(가) 쥔 " +
          lock + L"(" + kind + L")을 기다림");
  }
  return out;
}

std::wstring GameLockAddressText(
  std::wstring_view exe, std::uint64_t address, std::optional<std::uint64_t> rva)
{
  return rva ? GameFrameText(GameFrameRef{ std::wstring(exe), *rva }) : LockHex(address);
}

std::wstring GameLockHolderFrameText(const GameLockHolderFrame& frame)
{
  return frame.id ? L"ID " + std::to_wstring(*frame.id) + L"+" + LockHex(frame.id_offset) : GameFrameText(frame.frame);
}

std::wstring ComputeConfirmedEngineLockBucketKey(const EngineLockDeadlockInfo& deadlock)
{
  std::vector<std::pair<std::string, std::uint64_t>> locations;
  for (const auto& link : deadlock.cycle) {
    const auto& module = link.lock_rva ? deadlock.module : link.caller.module;
    auto name = module.empty() ? "?" : bucket::NarrowAsciiFallback(bucket::LowerTrimmed(module));
    if (!link.lock_rva) {
      name.insert(0, "heap:");
    }
    locations.emplace_back(std::move(name), link.lock_rva.value_or(module.empty() ? 0 : link.caller.offset));
  }
  std::sort(locations.begin(), locations.end());
  locations.erase(std::unique(locations.begin(), locations.end()), locations.end());
  std::ostringstream canonical;
  canonical << "v=1|kind=engine_lock_deadlock|locks=" << std::hex << std::nouppercase;
  for (std::size_t i = 0; i < locations.size(); ++i) {
    canonical << (i == 0 ? "" : ",") << locations[i].first << "+0x" << locations[i].second;
  }
  return ComputeHangBucketKey(canonical.str());
}

bool KoreanNumericHasBatchim(wchar_t last)
{
  return std::wstring_view(L"013678").find(last) != std::wstring_view::npos;
}

NearbyLockObject FindNearbyLockObject(
  const EngineLockDeadlockInfo::Link& link, const std::vector<FreezeThreadObjects>& threads)
{
  NearbyLockObject result{};
  if (link.lock_rva || !link.lock_address || !link.tid || !link.owner_tid) return result;
  for (const auto& thread : threads) {
    if (thread.tid != link.tid && thread.tid != link.owner_tid) continue;
    for (const auto& object : thread.objects) {
      if (!object.address || object.type_name.empty() || object.address > link.lock_address) continue;
      const auto offset = link.lock_address - object.address;
      if (offset > 0x100 || (!result.type.empty() && offset > result.offset)) continue;
      if (result.type.empty() || offset < result.offset) {
        result = { object.type_name, offset };
      } else if (result.type != object.type_name) {
        result.ambiguous = true;
      }
      result.seen_by_waiter |= thread.tid == link.tid;
      result.seen_by_owner |= thread.tid == link.owner_tid;
    }
  }
  if (result.ambiguous) result.type.clear();
  return result;
}

std::wstring DescribeConfirmedEngineLockCycle(
  const EngineLockDeadlockInfo& deadlock, bool en, const std::vector<FreezeThreadObjects>& objects)
{
  std::unordered_set<std::uint64_t> named;
  const auto nameLock = [&](std::uint64_t address, std::optional<std::uint64_t> rva) {
    auto name = GameLockAddressText(deadlock.module, address, rva);
    const bool hasBatchim = KoreanNumericHasBatchim(name.back());
    if (!rva && named.insert(address).second) {
      for (const auto& link : deadlock.cycle) {
        if (link.lock_address != address) continue;
        const auto object = FindNearbyLockObject(link, objects);
        if (!object.type.empty()) {
          name += (en ? L" (possibly " : L"(추정 위치 ") + object.type + L"+" + LockHex(object.offset) + L")";
        }
        break;
      }
    }
    if (!en) {
      name += hasBatchim ? L"을" : L"를";
    }
    return name;
  };

  std::wstring text;
  std::vector<std::uint32_t> otherParticipants = deadlock.participants;
  for (std::size_t i = 0; i < deadlock.cycle.size(); ++i) {
    const auto& wait = deadlock.cycle[i];
    const auto& held = deadlock.cycle[(i + deadlock.cycle.size() - 1) % deadlock.cycle.size()];
    const auto heldLock = nameLock(held.lock_address, held.lock_rva);
    const auto waitedLock = nameLock(wait.lock_address, wait.lock_rva);
    const auto tid = std::to_wstring(wait.tid);
    const bool read = held.held_as == "read";
    const bool inferred = held.evidence == "read_scope";
    if (en) {
      text += (i == 0 ? L"thread " : L"; thread ") + tid +
        (inferred ? L" likely held " : L" held ") + heldLock +
        (read ? L" for read" : L" for write") + L" and waited for " + waitedLock;
    } else {
      text += (i == 0 ? L"스레드 " : L", 스레드 ") + tid + (KoreanNumericHasBatchim(tid.back()) ? L"이 " : L"가 ") +
        heldLock + (inferred ? L" 읽기용으로 보유한 것으로 추정되며 " : read ? L" 읽기로 쥔 채 " : L" 쓰기로 쥔 채 ") + waitedLock +
        (i + 1 == deadlock.cycle.size() ? L" 기다렸습니다" : L" 기다렸고");
    }
    std::erase(otherParticipants, wait.tid);
  }
  if (!text.empty()) {
    text += L".";
  }
  if (!otherParticipants.empty()) {
    text += en ? L" Other deadlocked threads: " + JoinThreadIds(otherParticipants) + L"."
               : L" 스레드 " + JoinThreadIds(otherParticipants) + L"도 교착에 참여했습니다.";
  }
  for (const auto& bystander : deadlock.bystanders) {
    const auto lock = nameLock(bystander.lock_address, bystander.lock_rva);
    const auto tid = std::to_wstring(bystander.tid);
    text += en ? L" Thread " + tid + L" also waited for " + lock + L" but is outside the cycle, so it is not the cause."
               : L" 스레드 " + tid + L"도 " + lock + L" 기다렸지만 순환 밖이라 원인이 아닙니다.";
  }
  return text;
}

std::vector<GameLockWaitThread> FindGameLockWaits(
  const std::vector<GameLockThreadInput>& threads,
  const GameLockImage& image,
  const DumpMemoryReader& read,
  const std::vector<std::uint32_t>& dumpThreadIds)
{
  std::vector<GameLockWaitThread> waits;
  for (const auto& thread : threads) {
    const auto wait = ClassifyMainThreadWait(thread.top_frames);
    if (wait.kind != "engine_wait" || wait.wait_class != "sleep") {
      continue;
    }
    const auto site = WaitSiteIndex(thread.top_frames);
    if (!site || *site >= thread.frames.size() || thread.frames[*site].module.empty()) {
      continue;
    }
    auto entry = MakeWait(thread, *site);

    if (!image.writable.empty() && read) {
      // The lock it waits on is kept by the sleep and the lock function
      // (registers, their own frames); slots further up belong to its callers,
      // whose stale values to locks they already let go would add waits that
      // are not there. The lock function's frame ends at the slot holding the
      // return address into its caller; without that slot only the registers
      // are read.
      const auto isStackSlot = [](const std::wstring& location) { return location.rfind(L"RSP+", 0) == 0; };
      const std::uint64_t callerReturn = *site + 1 < thread.top_frames.size() ? thread.top_frames[*site + 1].pc : 0u;
      const auto frameEnd = static_cast<std::size_t>(
        std::find_if(thread.roots.begin(), thread.roots.end(), [&](const auto& root) {
          return callerReturn != 0u && isStackSlot(root.first) && root.second == callerReturn;
        }) - thread.roots.begin());
      for (std::size_t i = 0; i < thread.roots.size(); ++i) {
        const auto& [location, value] = thread.roots[i];
        if (entry.candidates.size() >= kGameLockMaxCandidates) {
          break;
        }
        if (isStackSlot(location) && i >= frameEnd) {
          continue;
        }
        if (!PointsIntoWritable(image.writable, value)) {
          continue;
        }
        const std::uint64_t rva = value - image.base;
        if (std::any_of(entry.candidates.begin(), entry.candidates.end(),
              [rva](const GameLockCandidate& c) { return c.rva == rva; })) {
          continue;
        }
        std::uint32_t words[2]{};
        if (!read(value, words, sizeof(words))) {
          continue;  // the dump does not hold it
        }
        const auto held = DecodeHeldLock(words[0], words[1]);
        if (held.kind == HeldKind::kNone || held.owner == thread.tid ||
            std::find(dumpThreadIds.begin(), dumpThreadIds.end(), held.owner) == dumpThreadIds.end()) {
          continue;
        }
        GameLockCandidate candidate{};
        candidate.location = location;
        candidate.rva = rva;
        candidate.kind = held.kind == HeldKind::kSpin ? "spin" : "rw_write";
        candidate.owner_tid = held.owner;
        candidate.count = held.count;
        candidate.address = value;
        entry.candidates.push_back(std::move(candidate));
      }
    }
    waits.push_back(std::move(entry));
  }
  for (auto& entry : waits) {
    for (auto& candidate : entry.candidates) {
      candidate.owner_waiting = std::any_of(waits.begin(), waits.end(),
        [&](const GameLockWaitThread& other) { return other.tid == candidate.owner_tid; });
    }
  }
  return waits;
}

std::vector<EngineLockDeadlockInfo::Link> FindEngineLockCycle(const std::vector<GameLockWaitThread>& waits)
{
  std::unordered_map<std::uint32_t, std::size_t> indexByTid;
  for (std::size_t i = 0; i < waits.size(); ++i) {
    indexByTid.emplace(waits[i].tid, i);
  }
  // Depth-first from each thread in order, along the first candidate (in the
  // helper's order) whose owner is waiting too; each step's choices are
  // tried in order, so the result does not depend on hash order.
  constexpr std::size_t kMaxCycleSearchSteps = 200'000;
  std::size_t steps = 0;
  for (std::size_t start = 0; start < waits.size(); ++start) {
    std::vector<EngineLockDeadlockInfo::Link> path;
    std::vector<std::size_t> onPath;
    std::vector<std::size_t> cursor;
    std::size_t current = start;
    cursor.push_back(0);
    onPath.push_back(current);
    while (!cursor.empty()) {
      const auto& candidates = waits[current].candidates;
      std::size_t& next = cursor.back();
      bool advanced = false;
      while (next < candidates.size()) {
        // A real deadlock closes within a few steps. Without a cycle the
        // search tries every simple path, which a dense graph (a damaged or
        // crafted dump) makes endless: give up instead.
        if (++steps > kMaxCycleSearchSteps) {
          return {};
        }
        const auto& candidate = candidates[next++];
        if (!candidate.owner_waiting) {
          continue;
        }
        const auto it = indexByTid.find(candidate.owner_tid);
        if (it == indexByTid.end()) {
          continue;
        }
        EngineLockDeadlockInfo::Link link{};
        link.tid = waits[current].tid;
        link.lock_rva = candidate.rva;
        link.kind = candidate.kind;
        link.owner_tid = candidate.owner_tid;
        if (it->second == start) {
          path.push_back(std::move(link));
          return path;
        }
        if (std::find(onPath.begin(), onPath.end(), it->second) != onPath.end()) {
          continue;  // a cycle that does not pass through start: found from its own start
        }
        path.push_back(std::move(link));
        current = it->second;
        onPath.push_back(current);
        cursor.push_back(0);
        advanced = true;
        break;
      }
      if (advanced) {
        continue;
      }
      cursor.pop_back();
      onPath.pop_back();
      if (!path.empty()) {
        path.pop_back();
      }
      if (!onPath.empty()) {
        current = onPath.back();
      }
    }
  }
  return {};
}

std::uint64_t Fnv1a64(const std::uint8_t* bytes, std::size_t size)
{
  return size == 0 ? skydiag::hash::kFnv1a64Offset
                   : skydiag::hash::Fnv1a64(std::string_view(reinterpret_cast<const char*>(bytes), size));
}

std::optional<GameLockFunctionMatcher::Match> GameLockFunctionMatcher::Find(std::uint64_t pc)
{
  if (pc < image_.base || pc >= image_.end || !image_.function_range || !read_) {
    return std::nullopt;
  }
  const auto range = image_.function_range(pc);
  if (!range || range->begin < image_.base || range->end > image_.end ||
      pc < range->begin || pc >= range->end) {
    return std::nullopt;
  }
  const auto size = range->end - range->begin;
  const auto [cached, inserted] = matches_.try_emplace(range->begin);
  if (inserted && std::any_of(table_.begin(), table_.end(), [size](const auto& fn) { return fn.size == size; })) {
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (read_(range->begin, bytes.data(), bytes.size())) {
      const auto hash = Fnv1a64(bytes.data(), bytes.size());
      for (const auto& fn : table_) {
        if (fn.size == size && fn.fnv1a64 == hash && fn.register_index < skydiag::game_locks::kRegisterNames.size()) {
          cached->second = Match{ &fn, *range, {} };
          if (fn.kind == VerifiedLockFunctionKind::kReadScope) {
            cached->second.acquire_target = ReadScopeAcquireTarget(bytes, range->begin, fn.acquire_call_offset);
          }
          break;
        }
      }
    }
  }
  if (cached->second.function && cached->second.function->size == size) {
    return cached->second;
  }
  return std::nullopt;
}

std::optional<GameLockFunctionMatcher::Match> GameLockFunctionMatcher::FindWaitSite(
  const std::vector<ModalStackFrame>& frames)
{
  const auto wait = ClassifyMainThreadWait(frames);
  if (wait.kind != "engine_wait" || wait.wait_class != "sleep") {
    return std::nullopt;
  }
  if (const auto site = WaitSiteIndex(frames)) {
    const auto match = Find(frames[*site].pc);
    if (match && match->function->kind != VerifiedLockFunctionKind::kReadScope &&
        frames[*site].pc - match->range.begin == match->function->return_offset) {
      return match;
    }
  }
  return std::nullopt;
}

namespace {

void ReadWaitLock(
  GameLockWaitTarget& target, const GameLockImage& image, const DumpMemoryReader& read,
  const VerifiedLockFunction& function, std::uint64_t address)
{
  target.known = true;
  target.function = function.kind == VerifiedLockFunctionKind::kLockRead ? "LockForRead" : "LockForWrite";
  target.register_name = skydiag::game_locks::kRegisterNames[function.register_index];
  target.address = address;
  if (address >= image.base && address < image.end) {
    target.rva = address - image.base;
  }
  target.state = "invalid";
  if (address == 0 || (address & 3) != 0 || address > UINT64_MAX - 7) {
    return;
  }
  std::uint32_t words[2]{};
  if (!read || !read(address, words, sizeof(words))) {
    target.state = "unreadable";
    return;
  }
  target.writer_tid = words[0];
  target.count = words[1] & skydiag::game_locks::kRwCountMask;
  const auto held = DecodeHeldLock(words[0], words[1]);
  if (held.kind == HeldKind::kRwWrite) {
    target.state = "write";
  } else if (skydiag::game_locks::RwReaders(words[0], words[1])) {
    target.state = "read";
  } else if (words[0] == 0 && words[1] == 0) {
    target.state = "free";
  }
}

GameLockCandidate ConfirmedEdge(
  const GameLockWaitTarget& target, std::uint32_t tid, bool ownerWaiting, std::optional<GameLockHolderFrame> frame = {})
{
  GameLockCandidate edge{};
  edge.location.assign(target.register_name.begin(), target.register_name.end());
  edge.rva = target.rva;
  edge.kind = frame ? "rw_read" : "rw_write";
  edge.owner_tid = tid;
  edge.count = target.count;
  edge.owner_waiting = ownerWaiting;
  edge.address = target.address;
  edge.evidence = frame ? "read_scope" : "lock_word";
  edge.holder_frame = std::move(frame);
  return edge;
}

}  // namespace

std::vector<GameLockWaitThread> FindConfirmedGameLockWaits(
  const std::vector<GameLockThreadInput>& threads, const GameLockImage& image,
  GameLockFunctionMatcher& functions, const DumpMemoryReader& read, const std::vector<std::uint32_t>& dumpThreadIds)
{
  std::vector<GameLockWaitThread> waits;
  using Reader = std::pair<std::uint32_t, GameLockHolderFrame>;
  std::unordered_map<std::uint64_t, std::vector<Reader>> readers;
  std::unordered_set<std::uint32_t> delayTids;
  for (const auto& thread : threads) {
    const auto wait = ClassifyMainThreadWait(thread.top_frames);
    const auto site = WaitSiteIndex(thread.top_frames);
    if (wait.kind != "engine_wait" || wait.wait_class != "sleep" ||
        !site || *site >= thread.frames.size() || thread.frames[*site].module.empty()) {
      continue;
    }
    delayTids.insert(thread.tid);
    if (thread.frame_registers.size() != thread.frames.size()) {
      continue;
    }
    const auto& regs = thread.frame_registers[*site];
    if (regs.valid && regs.pc == thread.top_frames[*site].pc) {
      if (const auto match = functions.FindWaitSite(thread.top_frames)) {
        auto entry = MakeWait(thread, *site);
        ReadWaitLock(entry.wait_lock, image, read, *match->function, regs.regs[match->function->register_index]);
        if (*site + 1 < thread.frames.size()) {
          entry.wait_lock.caller = thread.frames[*site + 1];
        }
        waits.push_back(std::move(entry));
      }
    }
    const auto end = std::min(thread.frames.size(), *site + 1 + kGameLockFrames);
    for (std::size_t i = *site + 1; i < end; ++i) {
      const auto& frame = thread.frames[i];
      const auto& holder = thread.frame_registers[i];
      if (!holder.valid || frame.module != image.module || holder.pc < image.base ||
          holder.pc - image.base != frame.offset) {
        continue;
      }
      const auto match = functions.Find(holder.pc);
      if (!match || match->function->kind != VerifiedLockFunctionKind::kReadScope ||
          holder.pc - match->range.begin != match->function->return_offset || !match->acquire_target) {
        continue;
      }
      // The scope's CALL can stay intact even when its callee was patched.
      const auto acquire = functions.Find(*match->acquire_target);
      if (!acquire || acquire->range.begin != *match->acquire_target ||
          acquire->function->kind != VerifiedLockFunctionKind::kLockRead) {
        continue;
      }
      auto& owners = readers[holder.regs[match->function->register_index]];
      if (std::none_of(owners.begin(), owners.end(), [&](const Reader& owner) { return owner.first == thread.tid; })) {
        const auto libraryId = image.function_id ? image.function_id(match->range.begin) : std::nullopt;
        GameLockHolderFrame location{
          frame, libraryId.value_or(match->function->id), match->function->return_offset };
        owners.emplace_back(thread.tid, std::move(location));
      }
    }
  }

  const std::unordered_set<std::uint32_t> dumpTids(dumpThreadIds.begin(), dumpThreadIds.end());
  for (auto& wait : waits) {
    const auto& target = wait.wait_lock;
    if (target.state == "write" && target.writer_tid != wait.tid && dumpTids.contains(target.writer_tid)) {
      wait.confirmed_candidates.push_back(ConfirmedEdge(target, target.writer_tid, delayTids.contains(target.writer_tid)));
    } else if (target.state == "read" && target.function == "LockForWrite") {
      const auto found = readers.find(target.address);
      if (found == readers.end() || found->second.size() > target.count ||
          std::any_of(found->second.begin(), found->second.end(), [&](const Reader& owner) { return owner.first == wait.tid; })) {
        continue;
      }
      for (const auto& [tid, frame] : found->second) {
        wait.confirmed_candidates.push_back(ConfirmedEdge(target, tid, true, frame));
      }
    }
  }
  return waits;
}

namespace {

struct ConfirmedLockEdge
{
  std::size_t owner;
  const GameLockCandidate* candidate;
};

// Two iterative passes find every strongly connected component.
std::vector<bool> ConfirmedCycleMembers(
  const std::vector<std::vector<ConfirmedLockEdge>>& outgoing, const std::vector<std::vector<std::size_t>>& incoming)
{
  std::vector<bool> seen(outgoing.size());
  std::vector<std::size_t> finished;
  for (std::size_t start = 0; start < outgoing.size(); ++start) {
    if (seen[start]) {
      continue;
    }
    std::vector<std::pair<std::size_t, std::size_t>> stack{ { start, 0 } };
    seen[start] = true;
    while (!stack.empty()) {
      auto& [vertex, next] = stack.back();
      if (next == outgoing[vertex].size()) {
        finished.push_back(vertex);
        stack.pop_back();
      } else {
        const auto to = outgoing[vertex][next++].owner;
        if (!seen[to]) {
          seen[to] = true;
          stack.emplace_back(to, 0);
        }
      }
    }
  }
  std::fill(seen.begin(), seen.end(), false);
  std::vector<bool> participants(outgoing.size());
  for (auto start = finished.rbegin(); start != finished.rend(); ++start) {
    if (seen[*start]) {
      continue;
    }
    std::vector<std::size_t> component{ *start };
    seen[*start] = true;
    for (std::size_t i = 0; i < component.size(); ++i) {
      for (const auto to : incoming[component[i]]) {
        if (!seen[to]) {
          seen[to] = true;
          component.push_back(to);
        }
      }
    }
    if (component.size() > 1) {
      for (const auto member : component) {
        participants[member] = true;
      }
    }
  }
  return participants;
}

std::vector<EngineLockDeadlockInfo::Link> FindConfirmedCycleFrom(
  const std::vector<GameLockWaitThread>& waits, const std::vector<std::vector<ConfirmedLockEdge>>& outgoing,
  std::size_t start)
{
  struct SearchFrame
  {
    std::size_t vertex;
    std::size_t next = 0;
    const GameLockCandidate* link = nullptr;
  };

  // The start is known to belong to a cycle. Look for an edge back to it,
  // exploring each vertex's outgoing edges only once even with shared successors.
  std::vector<bool> seen(waits.size());
  seen[start] = true;
  std::vector<SearchFrame> stack{ { start } };
  while (!stack.empty()) {
    auto& frame = stack.back();
    if (frame.next == outgoing[frame.vertex].size()) {
      stack.pop_back();
      continue;
    }
    const auto& edge = outgoing[frame.vertex][frame.next++];
    if (edge.owner == start) {
      frame.link = edge.candidate;
      break;
    }
    if (!seen[edge.owner]) {
      frame.link = edge.candidate;
      seen[edge.owner] = true;
      stack.push_back({ edge.owner });
    }
  }

  std::vector<EngineLockDeadlockInfo::Link> cycle;
  cycle.reserve(stack.size());
  for (const auto& frame : stack) {
    const auto& wait = waits[frame.vertex];
    const auto& edge = *frame.link;
    cycle.push_back({ wait.tid, edge.rva, edge.kind, edge.owner_tid, edge.address,
      edge.kind == "rw_read" ? "read" : "write", edge.evidence, edge.holder_frame, wait.wait_lock.caller,
      wait.wait_lock.function == "LockForRead" ? "read" : wait.wait_lock.function == "LockForWrite" ? "write" : "" });
  }
  return cycle;
}

}  // namespace

EngineLockDeadlockInfo FindConfirmedEngineLockCycle(const std::vector<GameLockWaitThread>& waits)
{
  std::unordered_map<std::uint32_t, std::size_t> index;
  for (std::size_t i = 0; i < waits.size(); ++i) {
    index.emplace(waits[i].tid, i);
  }
  std::vector<std::vector<ConfirmedLockEdge>> outgoing(waits.size());
  std::vector<std::vector<std::size_t>> incoming(waits.size());
  for (std::size_t i = 0; i < waits.size(); ++i) {
    for (const auto& edge : waits[i].confirmed_candidates) {
      const auto to = index.find(edge.owner_tid);
      if (edge.owner_waiting && to != index.end() && waits[i].tid != edge.owner_tid) {
        outgoing[i].push_back({ to->second, &edge });
        incoming[to->second].push_back(i);
      }
    }
  }

  EngineLockDeadlockInfo deadlock{};
  const auto members = ConfirmedCycleMembers(outgoing, incoming);
  for (std::size_t i = 0; i < waits.size(); ++i) {
    const auto& wait = waits[i];
    if (members[i]) {
      deadlock.participants.push_back(wait.tid);
    } else if (std::ranges::any_of(outgoing[i], [&](const auto& edge) { return members[edge.owner]; })) {
      deadlock.bystanders.push_back({ wait.tid, wait.wait_lock.address, wait.wait_lock.rva,
        wait.wait_lock.function == "LockForRead" ? "read" : "write" });
    }
  }
  if (deadlock.participants.empty()) {
    return deadlock;
  }

  // Confirmed waits have at most one edge to each owner. Use thread IDs for
  // both the start and successor order so the chosen cycle is reproducible.
  std::ranges::sort(deadlock.participants);
  std::ranges::sort(deadlock.bystanders, {}, &EngineLockDeadlockInfo::Bystander::tid);
  for (auto& edges : outgoing) {
    std::ranges::sort(edges, {}, [](const auto& edge) { return edge.candidate->owner_tid; });
  }
  deadlock.cycle = FindConfirmedCycleFrom(waits, outgoing, index.at(deadlock.participants.front()));
  deadlock.detected = true;
  deadlock.kind = "confirmed_cycle";
  return deadlock;
}

void ApplyConfirmedGameLockWaits(
  const std::vector<GameLockThreadInput>& threads, const GameLockImage& image, GameLockFunctionMatcher& functions,
  const DumpMemoryReader& read, const std::vector<std::uint32_t>& dumpThreadIds, AnalysisResult& out)
{
  if (out.engine_lock_deadlock.detected) {
    return;
  }
  auto waits = FindConfirmedGameLockWaits(threads, image, functions, read, dumpThreadIds);
  auto deadlock = FindConfirmedEngineLockCycle(waits);
  if (!deadlock.detected) {
    return;
  }
  std::unordered_set<std::uint32_t> relatedTids(deadlock.participants.begin(), deadlock.participants.end());
  for (const auto& bystander : deadlock.bystanders) {
    relatedTids.insert(bystander.tid);
  }
  deadlock.module = image.module;
  out.engine_lock_deadlock = std::move(deadlock);
  for (auto& wait : waits) {
    if (!relatedTids.contains(wait.tid)) {
      continue;
    }
    const auto existing = std::find_if(out.game_lock_waits.begin(), out.game_lock_waits.end(),
      [&](const auto& prior) { return prior.tid == wait.tid; });
    if (existing == out.game_lock_waits.end()) {
      wait.lock_only_thread = true;
      out.game_lock_waits.push_back(std::move(wait));
    } else {
      existing->wait_lock = std::move(wait.wait_lock);
      existing->confirmed_candidates = std::move(wait.confirmed_candidates);
    }
  }
}

}  // namespace skydiag::dump_tool
