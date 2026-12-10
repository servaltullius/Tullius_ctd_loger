#include "AnalyzerInternalsStackwalkPriv.h"

#include "GameLockWait.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace skydiag::dump_tool::internal::stackwalk_internal {
namespace {

using skydiag::dump_tool::minidump::ReadStreamSized;

static thread_local const MinidumpMemoryView* g_stackwalkMemView = nullptr;
static thread_local std::unordered_map<std::uint64_t, bool>* g_stackwalkUnwindLookups = nullptr;

// A dump can hold overlapping ranges: the helper adds crash-object memory
// (ADR-0010) that may lie inside memory the writer already included. Keep each
// address once, so the range found for an address is the one that holds it.
void FlattenOverlappingRanges(std::vector<MinidumpMemoryRange>& ranges)
{
  std::vector<MinidumpMemoryRange> flat;
  flat.reserve(ranges.size());
  for (auto range : ranges) {
    if (!flat.empty() && range.start < flat.back().end) {
      if (range.end <= flat.back().end) {
        continue;
      }
      range.bytes += static_cast<std::size_t>(flat.back().end - range.start);
      range.start = flat.back().end;
    }
    flat.push_back(range);
  }
  ranges.swap(flat);
}

BOOL CALLBACK ReadProcessMemoryFromMinidump64(HANDLE, DWORD64 baseAddr, PVOID buffer, DWORD size, LPDWORD bytesRead)
{
  if (bytesRead) {
    *bytesRead = 0;
  }
  if (!g_stackwalkMemView || !buffer || size == 0) {
    return FALSE;
  }
  std::size_t got = 0;
  const bool ok = g_stackwalkMemView->Read(static_cast<std::uint64_t>(baseAddr), buffer, static_cast<std::size_t>(size), got);
  if (bytesRead) {
    *bytesRead = static_cast<DWORD>(got);
  }
  return ok ? TRUE : FALSE;
}

// DbgHelp's own SymFunctionTableAccess64 reads .pdata through the process
// handle, which does not exist for a dump, so it returns nothing and the walk
// degrades to treating every stack slot as a return address.
PVOID CALLBACK FunctionTableAccessFromImages(HANDLE process, DWORD64 addrBase)
{
  const auto entry = g_stackwalkMemView
    ? FindUnwindEntry(process, *g_stackwalkMemView, static_cast<std::uint64_t>(addrBase))
    : SymFunctionTableAccess64(process, addrBase);
  if (g_stackwalkUnwindLookups) {
    g_stackwalkUnwindLookups->insert_or_assign(addrBase, entry != nullptr);
  }
  return entry;
}

}  // namespace

LocalImageMemory::LocalImageMemory(const std::vector<minidump::ModuleInfo>& modules)
{
  images_.reserve(modules.size());
  for (const auto& m : modules) {
    if (m.base != 0 && m.end > m.base && !m.path.empty()) {
      Image image{};
      image.module = &m;
      images_.push_back(image);
    }
  }
  std::sort(images_.begin(), images_.end(), [](const Image& a, const Image& b) {
    return a.module->base < b.module->base;
  });
}

LocalImageMemory::~LocalImageMemory()
{
  for (auto& image : images_) {
    if (image.handle) {
      FreeLibrary(image.handle);
    }
  }
}

const LocalImageMemory::Image* LocalImageMemory::Resolve(std::uint64_t addr) const
{
  const auto it = std::upper_bound(images_.begin(), images_.end(), addr, [](std::uint64_t value, const Image& image) {
    return value < image.module->base;
  });
  if (it == images_.begin()) {
    return nullptr;
  }
  auto& image = *(it - 1);
  if (addr >= image.module->end) {
    return nullptr;
  }
  if (!image.attempted) {
    image.attempted = true;
    if (IgnoreLocalImagesForTesting() || !minidump::IsLocalFixedDrivePath(image.module->path)) {
      return nullptr;
    }
    // Image-resource mapping lays sections out at their RVAs without running
    // or relocating anything; unwind data is RVA-based, so it reads correctly.
    const HMODULE handle = LoadLibraryExW(
      image.module->path.c_str(),
      nullptr,
      LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
    if (handle) {
      const auto* view = reinterpret_cast<const std::uint8_t*>(
        reinterpret_cast<ULONG_PTR>(handle) & ~static_cast<ULONG_PTR>(3));
      const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(view);
      // The low bits say how it was mapped: 2 as an image (sections at their
      // RVAs), 1 as a flat data file, which the loader can fall back to with
      // these flags and which the RVA reads below would misread; 0 is a
      // module this process already has loaded, an image too.
      const bool flatDataFile = (reinterpret_cast<ULONG_PTR>(handle) & 3u) == 1u;
      bool matches = !flatDataFile && dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0;
      if (matches) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(view + dos->e_lfanew);
        matches =
          nt->Signature == IMAGE_NT_SIGNATURE &&
          nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
          nt->FileHeader.TimeDateStamp == image.module->time_date_stamp &&
          static_cast<std::uint64_t>(nt->OptionalHeader.SizeOfImage) == (image.module->end - image.module->base);
      }
      if (matches) {
        image.handle = handle;
        image.view = view;
      } else {
        FreeLibrary(handle);
      }
    }
  }
  return image.view ? &image : nullptr;
}

bool LocalImageMemory::Read(std::uint64_t addr, void* dst, std::size_t n, std::size_t& outRead) const
{
  outRead = 0;
  if (!dst || n == 0) {
    return false;
  }
  const Image* image = Resolve(addr);
  if (!image) {
    return false;
  }
  const std::uint64_t avail = image->module->end - addr;
  const std::size_t copyN = static_cast<std::size_t>(std::min<std::uint64_t>(avail, static_cast<std::uint64_t>(n)));
  std::memcpy(dst, image->view + static_cast<std::size_t>(addr - image->module->base), copyN);
  outRead = copyN;
  return copyN > 0;
}

const RUNTIME_FUNCTION* LocalImageMemory::FindFunctionEntry(std::uint64_t addr) const
{
  const Image* image = Resolve(addr);
  if (!image) {
    return nullptr;
  }
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image->view);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image->view + dos->e_lfanew);
  const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
  const std::uint64_t imageSize = image->module->end - image->module->base;
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(RUNTIME_FUNCTION) ||
      static_cast<std::uint64_t>(dir.VirtualAddress) + dir.Size > imageSize) {
    return nullptr;
  }
  const auto* first = reinterpret_cast<const RUNTIME_FUNCTION*>(image->view + dir.VirtualAddress);
  const auto* last = first + (dir.Size / sizeof(RUNTIME_FUNCTION));
  const auto rva = static_cast<DWORD>(addr - image->module->base);
  // Entries are sorted by BeginAddress.
  const auto* it = std::upper_bound(first, last, rva, [](DWORD value, const RUNTIME_FUNCTION& entry) {
    return value < entry.BeginAddress;
  });
  if (it == first) {
    return nullptr;
  }
  --it;
  return (rva >= it->BeginAddress && rva < it->EndAddress) ? it : nullptr;
}

bool LocalImageMemory::IsKnownNonCodeAddress(std::uint64_t addr) const
{
  const Image* image = Resolve(addr);
  if (!image) {
    return false;
  }
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image->view);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image->view + dos->e_lfanew);
  const auto* section = IMAGE_FIRST_SECTION(nt);
  const auto rva = static_cast<std::uint64_t>(addr - image->module->base);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
    const std::uint64_t begin = section->VirtualAddress;
    const std::uint64_t size = section->Misc.VirtualSize != 0 ? section->Misc.VirtualSize : section->SizeOfRawData;
    if (rva >= begin && rva < begin + size) {
      return (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0;
    }
  }
  // Headers or a gap between sections: nothing executes there either.
  return true;
}

bool MinidumpMemoryView::Init(void* dumpBase, std::uint64_t dumpSize, const std::vector<minidump::ThreadRecord>* threads)
{
  ranges.clear();
  shared_ranges = nullptr;
  if (!dumpBase || dumpSize < sizeof(MINIDUMP_HEADER)) {
    return false;
  }

  const auto* base = static_cast<const std::uint8_t*>(dumpBase);

  // Prefer Memory64ListStream for FullMemory dumps.
  {
    void* ptr = nullptr;
    ULONG size = 0;
    if (ReadStreamSized(dumpBase, dumpSize, Memory64ListStream, &ptr, &size) && ptr && size >= sizeof(MINIDUMP_MEMORY64_LIST)) {
      const auto* list = static_cast<const MINIDUMP_MEMORY64_LIST*>(ptr);
      // Compared by division: count * 16 wraps for a count of 2^60 or more
      // and would pass, and reserve() would then throw for the whole analysis.
      const std::uint64_t fits =
        (static_cast<std::uint64_t>(size) - offsetof(MINIDUMP_MEMORY64_LIST, MemoryRanges)) /
        sizeof(MINIDUMP_MEMORY_DESCRIPTOR64);
      if (list->NumberOfMemoryRanges <= fits) {
        std::uint64_t cursor = list->BaseRva;
        ranges.reserve(static_cast<std::size_t>(list->NumberOfMemoryRanges));
        for (ULONG i = 0; i < list->NumberOfMemoryRanges; i++) {
          const auto& mr = list->MemoryRanges[i];
          if (mr.DataSize == 0) {
            continue;
          }
          if (cursor > dumpSize || mr.DataSize > (dumpSize - cursor)) {
            ranges.clear();
            break;
          }
          MinidumpMemoryRange r{};
          r.start = mr.StartOfMemoryRange;
          r.end = mr.StartOfMemoryRange + mr.DataSize;
          r.bytes = base + cursor;
          ranges.push_back(r);
          cursor += mr.DataSize;
        }
        if (!ranges.empty()) {
          std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
          FlattenOverlappingRanges(ranges);
          return true;
        }
      }
    }
  }

  // Fallback: MemoryListStream (typically contains thread stacks).
  {
    void* ptr = nullptr;
    ULONG size = 0;
    if (!ReadStreamSized(dumpBase, dumpSize, MemoryListStream, &ptr, &size) || !ptr || size < sizeof(MINIDUMP_MEMORY_LIST)) {
      // Some dumps omit MemoryListStream but still include per-thread stack memory in ThreadListStream.
      if (!threads || threads->empty()) {
        return false;
      }
      ranges.reserve(threads->size());
      for (const auto& tr : *threads) {
        const std::uint64_t rva = static_cast<std::uint64_t>(tr.stack.Memory.Rva);
        const std::uint64_t sz = static_cast<std::uint64_t>(tr.stack.Memory.DataSize);
        if (rva == 0 || sz == 0) {
          continue;
        }
        if (rva > dumpSize || sz > (dumpSize - rva)) {
          continue;
        }
        MinidumpMemoryRange r{};
        r.start = tr.stack.StartOfMemoryRange;
        r.end = tr.stack.StartOfMemoryRange + sz;
        r.bytes = base + rva;
        ranges.push_back(r);
      }
      if (!ranges.empty()) {
        std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
        FlattenOverlappingRanges(ranges);
      }
      return !ranges.empty();
    }

    const auto* list = static_cast<const MINIDUMP_MEMORY_LIST*>(ptr);
    const std::uint64_t need =
      static_cast<std::uint64_t>(offsetof(MINIDUMP_MEMORY_LIST, MemoryRanges)) +
      static_cast<std::uint64_t>(list->NumberOfMemoryRanges) * static_cast<std::uint64_t>(sizeof(MINIDUMP_MEMORY_DESCRIPTOR));
    if (need > static_cast<std::uint64_t>(size)) {
      return false;
    }

    ranges.reserve(static_cast<std::size_t>(list->NumberOfMemoryRanges));
    for (ULONG i = 0; i < list->NumberOfMemoryRanges; i++) {
      const auto& mr = list->MemoryRanges[i];
      const std::uint64_t rva = static_cast<std::uint64_t>(mr.Memory.Rva);
      const std::uint64_t sz = static_cast<std::uint64_t>(mr.Memory.DataSize);
      if (rva == 0 || sz == 0) {
        continue;
      }
      if (rva > dumpSize || sz > (dumpSize - rva)) {
        continue;
      }
      MinidumpMemoryRange r{};
      r.start = mr.StartOfMemoryRange;
      r.end = mr.StartOfMemoryRange + sz;
      r.bytes = base + rva;
      ranges.push_back(r);
    }

    if (!ranges.empty()) {
      std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
      FlattenOverlappingRanges(ranges);
    }
    return !ranges.empty();
  }
}

bool MinidumpMemoryView::Read(std::uint64_t addr, void* dst, std::size_t n, std::size_t& outRead) const
{
  if (ReadDump(addr, dst, n, outRead)) {
    // The dump's range can end inside the request (its window around a stack
    // value stops there): the rest is memory the dump does not have, which the
    // matching local file fills in as for any other such address.
    if (outRead < n && image_fallback) {
      std::size_t more = 0;
      if (image_fallback->Read(addr + outRead, static_cast<std::uint8_t*>(dst) + outRead, n - outRead, more)) {
        outRead += more;
      }
    }
    return true;
  }
  if (!dst || n == 0 || ActiveRanges().empty()) {
    return false;
  }
  return image_fallback && image_fallback->Read(addr, dst, n, outRead);
}

bool MinidumpMemoryView::ReadDump(std::uint64_t addr, void* dst, std::size_t n, std::size_t& outRead) const
{
  outRead = 0;
  const auto& active = ActiveRanges();
  if (!dst || n == 0 || active.empty()) {
    return false;
  }

  const auto it = std::upper_bound(active.begin(), active.end(), addr, [](std::uint64_t value, const MinidumpMemoryRange& r) {
    return value < r.start;
  });
  if (it == active.begin()) {
    return false;
  }
  auto current = it - 1;
  if (addr < current->start || addr >= current->end || !current->bytes) {
    return false;
  }
  // Continue into ranges that start exactly where the previous one ends.
  auto* out = static_cast<std::uint8_t*>(dst);
  std::uint64_t cursor = addr;
  while (outRead < n) {
    const std::uint64_t avail = current->end - cursor;
    const std::size_t copyN = static_cast<std::size_t>(std::min<std::uint64_t>(avail, static_cast<std::uint64_t>(n - outRead)));
    std::memcpy(out + outRead, current->bytes + static_cast<std::size_t>(cursor - current->start), copyN);
    outRead += copyN;
    cursor += copyN;
    ++current;
    if (outRead == n || current == active.end() || current->start != cursor || !current->bytes) {
      break;
    }
  }
  return outRead > 0;
}

PVOID FindUnwindEntry(HANDLE process, const MinidumpMemoryView& mem, std::uint64_t addr)
{
  if (mem.image_fallback) {
    if (const auto* entry = mem.image_fallback->FindFunctionEntry(addr)) {
      return const_cast<RUNTIME_FUNCTION*>(entry);
    }
  }
  // No matching local file (for example after a Windows update): the dump's
  // own .pdata, when it carries it (ADR-0011).
  if (mem.dump_images) {
    if (const auto* entry = mem.dump_images->FindFunctionEntry(addr)) {
      return const_cast<RUNTIME_FUNCTION*>(entry);
    }
  }
  return SymFunctionTableAccess64(process, addr);
}

std::optional<std::uint64_t> FindFunctionStart(const MinidumpMemoryView& mem, std::uint64_t moduleBase, std::uint64_t pc)
{
  const RUNTIME_FUNCTION* found = mem.image_fallback ? mem.image_fallback->FindFunctionEntry(pc) : nullptr;
  if (!found && mem.dump_images) {
    found = mem.dump_images->FindFunctionEntry(pc);
  }
  if (!found) {
    return std::nullopt;
  }
  RUNTIME_FUNCTION entry = *found;
  // Bounded: a corrupt chain must not loop.
  for (int depth = 0; depth < 8; ++depth) {
    std::size_t got = 0;
    // UnwindData with the low bit set points at another RUNTIME_FUNCTION.
    if ((entry.UnwindData & 1u) != 0u) {
      RUNTIME_FUNCTION next{};
      if (!mem.Read(moduleBase + (entry.UnwindData & ~1u), &next, sizeof(next), got) || got != sizeof(next)) {
        return std::nullopt;
      }
      entry = next;
      continue;
    }
    // UNWIND_INFO: version:3 flags:5, prolog size, code count, frame register.
    std::uint8_t header[4]{};
    if (!mem.Read(moduleBase + entry.UnwindData, header, sizeof(header), got) || got != sizeof(header)) {
      return std::nullopt;
    }
    if (((header[0] >> 3) & UNW_FLAG_CHAININFO) == 0) {
      return moduleBase + entry.BeginAddress;
    }
    // A chained entry is a fragment; the RUNTIME_FUNCTION of the function it
    // belongs to follows the (even-padded) unwind codes.
    const std::uint64_t codesBytes = static_cast<std::uint64_t>((header[2] + 1u) & ~1u) * 2u;
    RUNTIME_FUNCTION parent{};
    if (!mem.Read(moduleBase + entry.UnwindData + sizeof(header) + codesBytes, &parent, sizeof(parent), got) ||
        got != sizeof(parent)) {
      return std::nullopt;
    }
    entry = parent;
  }
  return std::nullopt;
}

std::vector<std::uint64_t> StackWalkAddrsForContext(
  HANDLE process,
  const MinidumpMemoryView& mem,
  const CONTEXT& inCtx,
  std::size_t maxFrames,
  StackWalkEnd* outEnd,
  std::vector<std::uint64_t>* outSps,
  std::vector<FrameRegisters>* outRegs)
{
  std::vector<std::uint64_t> pcs;
  if (outSps) {
    outSps->clear();
  }
  if (outRegs) {
    outRegs->clear();
  }
  StackWalkEnd end{};
  if (!process || maxFrames == 0) {
    return pcs;
  }

  CONTEXT ctx = inCtx;
  STACKFRAME64 frame{};
  frame.AddrPC.Offset = ctx.Rip;
  frame.AddrPC.Mode = AddrModeFlat;
  frame.AddrFrame.Offset = ctx.Rbp;
  frame.AddrFrame.Mode = AddrModeFlat;
  frame.AddrStack.Offset = ctx.Rsp;
  frame.AddrStack.Mode = AddrModeFlat;

  g_stackwalkMemView = &mem;
  std::unordered_map<std::uint64_t, bool> unwindLookups;
  g_stackwalkUnwindLookups = outRegs ? &unwindLookups : nullptr;
  bool innerFramesTrusted = true;
  const HANDLE thread = GetCurrentThread();

  // The first StackWalk64 call reports the context's own frame; each later
  // call unwinds one caller. Stop when unwinding fails or makes no progress.
  constexpr std::size_t kMaxHard = 128;
  const std::size_t limit = std::min(maxFrames, kMaxHard);
  DWORD64 lastPc = 0;
  DWORD64 lastSp = 0;
  end.stop = StackWalkStop::kFrameLimit;
  for (std::size_t i = 0; i < limit; i++) {
    const BOOL ok = StackWalk64(
      IMAGE_FILE_MACHINE_AMD64,
      process,
      thread,
      &frame,
      &ctx,
      ReadProcessMemoryFromMinidump64,
      FunctionTableAccessFromImages,
      SymGetModuleBase64,
      nullptr);
    if (!ok) {
      end = { StackWalkStop::kWalkEnded, 0 };
      break;
    }
    const DWORD64 pc = frame.AddrPC.Offset;
    const DWORD64 sp = frame.AddrStack.Offset;
    if (pc == 0 || (!pcs.empty() && pc == lastPc && sp == lastSp)) {
      end = { StackWalkStop::kNoProgress, 0 };
      break;
    }
    // A caller frame must belong to a known module.
    if (!pcs.empty() && SymGetModuleBase64(process, pc) == 0) {
      end = { StackWalkStop::kOutsideModules, static_cast<std::uint64_t>(pc) };
      break;
    }
    // ...and point into its code. A data address here (such as a vtable in
    // .rdata) means the unwind read a stack slot that no longer holds the
    // return address, e.g. because the thread kept running after the fault.
    if (!pcs.empty() && mem.image_fallback && mem.image_fallback->IsKnownNonCodeAddress(pc)) {
      end = { StackWalkStop::kNonCode, static_cast<std::uint64_t>(pc) };
      break;
    }
    if (outRegs) {
      if (!pcs.empty()) {
        const auto foundUnwind = [&](std::uint64_t address) {
          const auto found = unwindLookups.find(address);
          return found != unwindLookups.end() && found->second;
        };
        // DbgHelp can look up a caller's return address at the call site.
        innerFramesTrusted = CallerRegistersTrusted(
          innerFramesTrusted, foundUnwind(lastPc) || foundUnwind(lastPc - 1));
      }
      outRegs->push_back({ FrameRegistersValid(pc, ctx.Rip, innerFramesTrusted), pc, sp,
        { ctx.Rbx, ctx.Rbp, ctx.Rsi, ctx.Rdi, ctx.R12, ctx.R13, ctx.R14, ctx.R15 } });
    }
    pcs.push_back(static_cast<std::uint64_t>(pc));
    if (outSps) {
      // ADR-0039: the frame's stack pointer, where a dispatcher's frame
      // holds the CONTEXT of the exception it dispatches.
      outSps->push_back(static_cast<std::uint64_t>(sp));
    }
    lastPc = pc;
    lastSp = sp;
    // Only the innermost frame may legitimately be a leaf function. A caller
    // frame without an unwind entry would be unwound by guessing the next
    // stack slot, which yields heap and data addresses rather than callers.
    // (STACKFRAME64::FuncTableEntry is not filled on x64, so look it up.)
    if (pcs.size() > 1u && FindUnwindEntry(process, mem, pc) == nullptr) {
      end = { StackWalkStop::kNoUnwind, static_cast<std::uint64_t>(pc) };
      break;
    }
  }

  g_stackwalkMemView = nullptr;
  g_stackwalkUnwindLookups = nullptr;
  if (outEnd) {
    *outEnd = end;
  }
  return pcs;
}

}  // namespace skydiag::dump_tool::internal::stackwalk_internal

