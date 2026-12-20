#include "CrashObjectMemory.h"

#include <algorithm>
#include <array>
#include <unordered_set>
#include <utility>

#include "SkyrimDiagExtraData.h"
#include "SkyrimDiagFormMap.h"
#include "SkyrimDiagNativeFunction.h"
#include "SkyrimDiagPackage.h"
#include "SkyrimDiagRtti.h"

namespace skydiag::helper::internal {
namespace {

// Bytes kept from the start of each object found, for fields read later.
constexpr std::uint32_t kObjectWindowBytes = 0x100;
// Regions PageCheck remembers before it starts over.
constexpr std::size_t kMaxCachedRegions = 64;

// Committed and readable, and never a guard page: a read there would take the
// guard away (a thread stack could then no longer grow). Executable pages
// count only inside a module image, where a hook may have left the RTTI in
// .rdata writable and executable; elsewhere they hold no objects.
bool ReadableRegion(const MEMORY_BASIC_INFORMATION& info)
{
  if (info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
    return false;
  }
  const DWORD access = info.Protect & 0xFFu;
  constexpr DWORD kExecutable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  if ((access & kExecutable) != 0) {
    return info.Type == MEM_IMAGE && access != PAGE_EXECUTE;
  }
  return (access & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY)) != 0;
}

// Which pages of a process a read may touch, from VirtualQueryEx, remembered
// per region.
class PageCheck
{
public:
  explicit PageCheck(HANDLE process) : process_(process) {}

  bool Readable(std::uint64_t address, std::size_t size)
  {
    if (size == 0 || address + size < address) {
      return false;
    }
    const std::uint64_t end = address + size;
    for (std::uint64_t at = address; at < end;) {
      const Region* region = Find(at);
      if (!region) {
        region = Query(at);
      }
      if (!region || !region->readable) {
        return false;
      }
      at = region->end;
    }
    return true;
  }

private:
  struct Region
  {
    std::uint64_t base = 0;
    std::uint64_t end = 0;
    bool readable = false;
  };

  const Region* Find(std::uint64_t address) const
  {
    for (const auto& region : regions_) {
      if (address >= region.base && address < region.end) {
        return &region;
      }
    }
    return nullptr;
  }

  const Region* Query(std::uint64_t address)
  {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQueryEx(process_, reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) != sizeof(info) ||
        info.RegionSize == 0) {
      return nullptr;
    }
    if (regions_.size() >= kMaxCachedRegions) {
      regions_.clear();
    }
    const auto base = reinterpret_cast<std::uint64_t>(info.BaseAddress);
    regions_.push_back(Region{ base, base + info.RegionSize, ReadableRegion(info) });
    return &regions_.back();
  }

  HANDLE process_;
  std::vector<Region> regions_;
};

class RecordingReader
{
public:
  // pages: null reads without checking the pages first (a crashed game).
  RecordingReader(HANDLE process, std::size_t budget, PageCheck* pages)
    : process_(process), budget_(budget), pages_(pages)
  {}

  bool operator()(std::uint64_t address, void* destination, std::size_t size) const
  {
    if (size == 0 || bytes_ + size > budget_ || (pages_ && !pages_->Readable(address, size))) {
      return false;
    }
    SIZE_T got = 0;
    if (!ReadProcessMemory(process_, reinterpret_cast<LPCVOID>(address), destination, size, &got) || got != size) {
      return false;
    }
    reads_.push_back(ExtraDumpMemory{ address, static_cast<std::uint32_t>(size) });
    bytes_ += size;
    return true;
  }

  bool OverBudget() const { return bytes_ >= budget_; }
  std::size_t Mark() const { return reads_.size(); }
  // Forgets the reads made since `mark` (a value that was not an object).
  void Rewind(std::size_t mark) const
  {
    for (std::size_t i = mark; i < reads_.size(); ++i) {
      bytes_ -= reads_[i].size;
    }
    reads_.resize(mark);
  }
  std::vector<ExtraDumpMemory>& Reads() const { return reads_; }

private:
  HANDLE process_;
  std::size_t budget_;
  PageCheck* pages_;
  mutable std::vector<ExtraDumpMemory> reads_;
  mutable std::size_t bytes_ = 0;
};

std::array<DWORD64, 15> RegisterValues(const CONTEXT& context)
{
  return {
    context.Rax, context.Rbx, context.Rcx, context.Rdx, context.Rsi, context.Rdi, context.Rbp, context.R8,
    context.R9,  context.R10, context.R11, context.R12, context.R13, context.R14, context.R15,
  };
}

std::vector<std::uint64_t> CollectRoots(HANDLE process, const CONTEXT& context, PageCheck* pages)
{
  const auto registers = RegisterValues(context);
  std::vector<std::uint64_t> roots(registers.begin(), registers.end());

  // The stack itself is already in the dump; only its values are needed here.
  std::array<std::uint64_t, kCrashObjectStackBytes / 8> slots{};
  for (std::size_t offset = 0; offset < kCrashObjectStackBytes; offset += 0x100) {
    SIZE_T got = 0;
    if ((pages && !pages->Readable(context.Rsp + offset, 0x100)) ||
        !ReadProcessMemory(process, reinterpret_cast<LPCVOID>(context.Rsp + offset), &slots[offset / 8], 0x100, &got) ||
        got != 0x100) {
      break;  // the stack ends here
    }
    roots.insert(roots.end(), slots.begin() + static_cast<std::ptrdiff_t>(offset / 8),
      slots.begin() + static_cast<std::ptrdiff_t>((offset + 0x100) / 8));
  }
  return roots;
}

std::vector<ExtraDumpMemory> CollectObjectMemory(
  HANDLE process,
  const CONTEXT& context,
  std::size_t budget,
  std::chrono::steady_clock::time_point deadline,
  PageCheck* pages,
  std::uint64_t allFormsSlot)
{
  if (!process) {
    return {};
  }
  RecordingReader reader(process, budget, pages);
  const bool timed = deadline != std::chrono::steady_clock::time_point::max();
  // ADR-0033: a register holding a FormID where a pointer belongs. The
  // lookup's reads stay in the dump with the form it found, so the analyzer
  // can run the same lookup; one that finds nothing leaves nothing. The forms
  // found are read first: the analyzer can name one only if its object is in
  // the dump, which the budget must not cut.
  std::vector<std::uint64_t> roots;
  if (allFormsSlot != 0u) {
    for (const auto value : RegisterValues(context)) {
      if (!skydiag::form_map::IsFormIdCandidate(value)) {
        continue;
      }
      const auto mark = reader.Mark();
      if (const auto form = skydiag::form_map::FindForm(reader, allFormsSlot, static_cast<std::uint32_t>(value))) {
        roots.push_back(*form);
      } else {
        reader.Rewind(mark);
      }
    }
  }
  const auto pointerRoots = CollectRoots(process, context, pages);
  roots.insert(roots.end(), pointerRoots.begin(), pointerRoots.end());
  std::unordered_set<std::uint64_t> seen;
  std::array<std::uint8_t, kObjectWindowBytes> window{};
  for (const auto root : roots) {
    if (reader.OverBudget() || (timed && std::chrono::steady_clock::now() >= deadline)) {
      break;
    }
    if (!seen.insert(root).second) {
      continue;
    }
    const auto mark = reader.Mark();
    const auto object = skydiag::rtti::ReadObject(reader, root);
    if (!object) {
      reader.Rewind(mark);
      continue;
    }
    // Keep the start of the object as well; a shorter read near the end of
    // its allocation is better than none.
    if (!reader(object->complete_object, window.data(), window.size())) {
      reader(object->complete_object, window.data(), 0x40);
    }
    // An AI package: the package it was made from and its data entries, one
    // pointer further than the registers and stack reach (shared/SkyrimDiagPackage.h).
    if (skydiag::package::IsPackage(*object)) {
      (void)skydiag::package::ReadPackageLinks(reader, object->complete_object);
    }
    // A Papyrus native function: the names scripts call it by, which the
    // plugin's symbols do not give (shared/SkyrimDiagNativeFunction.h).
    if (skydiag::native_function::IsNativeFunction(*object)) {
      (void)skydiag::native_function::ReadNames(reader, object->complete_object);
    }
    // An actor from a leveled list: the NPC it was rolled from, whose plugin
    // its temporary base lacks (shared/SkyrimDiagExtraData.h).
    if (object->has_base_object && skydiag::extra_data::IsRuntimeFormId(object->base_form_id)) {
      (void)skydiag::extra_data::ReadLeveledOriginal(reader, object->complete_object);
    }
  }
  return MergeExtraDumpMemory(std::move(reader.Reads()));
}

}  // namespace

bool IsReadableRegion(const MEMORY_BASIC_INFORMATION& info)
{
  return ReadableRegion(info);
}

std::vector<ExtraDumpMemory> MergeExtraDumpMemory(std::vector<ExtraDumpMemory> ranges)
{
  std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) { return a.base < b.base; });
  std::vector<ExtraDumpMemory> merged;
  for (const auto& range : ranges) {
    if (range.size == 0) {
      continue;
    }
    if (!merged.empty()) {
      auto& last = merged.back();
      const std::uint64_t lastEnd = last.base + last.size;
      if (range.base <= lastEnd) {
        const std::uint64_t end = std::max(lastEnd, range.base + range.size);
        if (end - last.base <= 0xFFFFFFFFull) {
          last.size = static_cast<std::uint32_t>(end - last.base);
          continue;
        }
      }
    }
    merged.push_back(range);
  }
  return merged;
}

std::vector<ExtraDumpMemory> CollectCrashObjectMemory(HANDLE process, const CONTEXT& context, std::uint64_t allFormsSlot)
{
  // The crashing thread is held in its crash handler, so what it points at
  // stays put. Other game threads run on: a table they change (the FormID
  // table, ADR-0033) is read with the checks of shared/SkyrimDiagFormMap.h.
  // Guard-page filtering via PageCheck prevents ReadProcessMemory from
  // consuming one-shot PAGE_GUARD pages on a still-live first-chance fault.
  PageCheck pages(process);
  return CollectObjectMemory(process, context, kCrashObjectMemoryBudget, std::chrono::steady_clock::time_point::max(),
    &pages, allFormsSlot);
}

std::vector<ExtraDumpMemory> CollectThreadObjectMemory(
  HANDLE process,
  const CONTEXT& context,
  std::size_t budgetBytes,
  std::chrono::steady_clock::time_point deadline)
{
  PageCheck pages(process);
  return CollectObjectMemory(process, context, budgetBytes, deadline, &pages, /*allFormsSlot=*/0u);
}

}  // namespace skydiag::helper::internal
