#pragma once

#include "AnalyzerInternals.h"
#include "EarlierException.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace skydiag::dump_tool::internal::stackwalk_internal {

struct MinidumpMemoryRange
{
  std::uint64_t start = 0;
  std::uint64_t end = 0;
  const std::uint8_t* bytes = nullptr;  // points into mapped dump file
};

// Read-only image-layout views of local module files. Used only for memory the
// dump does not contain (typically unwind data of system DLLs), and only when
// the local file has the dump module's TimeDateStamp and SizeOfImage.
class LocalImageMemory
{
public:
  explicit LocalImageMemory(const std::vector<minidump::ModuleInfo>& modules);
  ~LocalImageMemory();
  LocalImageMemory(const LocalImageMemory&) = delete;
  LocalImageMemory& operator=(const LocalImageMemory&) = delete;

  bool Read(std::uint64_t addr, void* dst, std::size_t n, std::size_t& outRead) const;

  // The verified local image of the module at addr, laid out as in memory;
  // empty when there is none. Valid for the lifetime of this object.
  std::span<const std::uint8_t> ImageAt(std::uint64_t addr) const;

  // x64 unwind entry (.pdata) covering addr, or nullptr when the module has no
  // verified local image or the address is in a leaf function. The pointer
  // stays valid for the lifetime of this object.
  const RUNTIME_FUNCTION* FindFunctionEntry(std::uint64_t addr) const;

  // True only when the module has a verified local image and addr is not in
  // one of its executable sections (for example a vtable in .rdata). False
  // when that cannot be checked.
  bool IsKnownNonCodeAddress(std::uint64_t addr) const;

private:
  struct Image
  {
    const minidump::ModuleInfo* module = nullptr;
    bool attempted = false;
    HMODULE handle = nullptr;
    const std::uint8_t* view = nullptr;
  };
  const Image* Resolve(std::uint64_t addr) const;

  mutable std::vector<Image> images_;
};

class DumpImageData;

// True when SKYDIAG_STACKWALK_IGNORE_LOCAL_IMAGES=1: local module files are
// treated as not matching, as after a Windows update. Tests use it to prove a
// dump carries what its stack walk needs (ADR-0011).
bool IgnoreLocalImagesForTesting();

// True when the local file at module.path is the same build as the dump's
// module (TimeDateStamp and SizeOfImage), or the dump does not say.
bool LocalFileMatchesModule(const minidump::ModuleInfo& module);

struct MinidumpMemoryView
{
  std::vector<MinidumpMemoryRange> ranges;
  // Optional borrowed view of an immutable dump-only MinidumpMemoryView's
  // ranges so multiple analysis passes share one parsed/sorted index without
  // copying ranges or mixing image_fallback into dump-only readers.
  const std::vector<MinidumpMemoryRange>* shared_ranges = nullptr;
  const LocalImageMemory* image_fallback = nullptr;
  // Unwind entries from the dump's own .pdata, for modules whose local file
  // does not match (ADR-0011).
  const DumpImageData* dump_images = nullptr;

  bool Init(void* dumpBase, std::uint64_t dumpSize, const std::vector<minidump::ThreadRecord>* threads);

  const std::vector<MinidumpMemoryRange>& ActiveRanges() const noexcept
  {
    return shared_ranges ? *shared_ranges : ranges;
  }

  void InitFromShared(const MinidumpMemoryView& dumpOnly) noexcept
  {
    ranges.clear();
    shared_ranges = &dumpOnly.ActiveRanges();
    image_fallback = nullptr;
    dump_images = nullptr;
  }

  // The dump's memory, and for an address the dump does not have, the
  // matching local module file (image_fallback): a request the dump covers
  // only in part gets the rest from that file.
  bool Read(std::uint64_t addr, void* dst, std::size_t n, std::size_t& outRead) const;

  // The dump's own memory only. For code bytes of the game: a local
  // SkyrimSE.exe has its code encrypted on disk.
  bool ReadDump(std::uint64_t addr, void* dst, std::size_t n, std::size_t& outRead) const;
};


inline const MinidumpMemoryView* DumpMemoryOrOwn(
  const MinidumpMemoryView* shared, MinidumpMemoryView& owned, void* dumpBase, std::uint64_t dumpSize,
  const std::vector<minidump::ThreadRecord>& threads)
{
  if (shared) {
    return shared->ActiveRanges().empty() ? nullptr : shared;
  }
  return owned.Init(dumpBase, dumpSize, &threads) ? &owned : nullptr;
}

inline bool InitStackwalkMemory(
  const MinidumpMemoryView* shared, MinidumpMemoryView& memory, void* dumpBase, std::uint64_t dumpSize,
  const std::vector<minidump::ThreadRecord>& threads)
{
  if (shared) {
    memory.InitFromShared(*shared);
    return !memory.ActiveRanges().empty();
  }
  return memory.Init(dumpBase, dumpSize, &threads);
}

inline auto DumpOnlyReader(const MinidumpMemoryView& memory)
{
  return [&memory](std::uint64_t address, void* destination, std::size_t size) {
    std::size_t got = 0;
    return memory.ReadDump(address, destination, size, got) && got == size;
  };
}

// ADR-0011: PE data that the dump itself carries for a module (headers,
// exception directory, export directory). The helper adds it for Windows
// modules; crash dumps also carry it for modules with code segments.
class DumpImageData
{
public:
  struct Export
  {
    std::uint32_t rva = 0;
    std::uint32_t size = 0;  // up to the next export, capped
    std::string name;
  };

  DumpImageData(const MinidumpMemoryView& memory, const std::vector<minidump::ModuleInfo>& modules,
                bool allowLocalFallback = false);

  // x64 unwind entry covering addr from the dump's .pdata, or nullptr. The
  // pointer stays valid for the next 15 calls.
  const RUNTIME_FUNCTION* FindFunctionEntry(std::uint64_t addr) const;

  // Named exports sorted by RVA, from the dump and optionally a matching
  // local image. Forwarders are left out.
  std::vector<Export> ReadExports(const minidump::ModuleInfo& module,
                                  std::span<const std::string_view> wanted = {}) const;

private:
  struct Directories
  {
    bool ok = false;
    std::uint32_t exception_rva = 0;
    std::uint32_t exception_size = 0;
    std::uint32_t export_rva = 0;
    std::uint32_t export_size = 0;
  };

  bool Read(std::uint64_t addr, void* dst, std::size_t n) const;
  const minidump::ModuleInfo* ModuleFor(std::uint64_t addr) const;
  const Directories& DirectoriesFor(const minidump::ModuleInfo& module) const;

  const MinidumpMemoryView* memory_ = nullptr;
  bool allow_local_fallback_ = false;
  const std::vector<minidump::ModuleInfo>* modules_ = nullptr;
  mutable std::unordered_map<std::uint64_t, Directories> directories_;
  mutable std::array<RUNTIME_FUNCTION, 16> entries_{};
  mutable std::size_t next_entry_ = 0;
};

struct SymSession
{
  HANDLE process = nullptr;  // identifies the DbgHelp session; no real process
  HMODULE ownedMsdiaModule = nullptr;
  bool ok = false;
  std::wstring searchPath;
  std::wstring cachePath;
  std::wstring dbghelpPath;
  std::wstring dbghelpVersion;
  std::wstring msdiaPath;
  bool msdiaAvailable = false;
  bool symbolCacheReady = false;
  bool runtimeDegraded = false;
  bool usedOnlineSymbolSource = false;
  std::vector<std::wstring> runtimeDiagnostics;
  // Modules loaded without their local file (it was missing or a different
  // build); EnsureDumpExportSymbolsForAddresses names them from the dump (ADR-0011).
  std::vector<const minidump::ModuleInfo*> virtualModules;
  std::unordered_map<std::uint64_t, const minidump::ModuleInfo*> virtualModulesByBase;
  std::unique_lock<std::mutex> dbghelp_lock;

  explicit SymSession(const std::vector<minidump::ModuleInfo>& modules, bool allowOnlineSymbols);
  ~SymSession();
};

// A return address can be just past the function containing the call.
constexpr std::uint64_t PcForFunctionLookup(std::uint64_t pc, std::uint64_t moduleBase, bool returnAddress)
{
  return returnAddress && pc > moduleBase ? pc - 1u : pc;
}

// Start of the function containing pc, following chained unwind entries to
// the primary one (a function split into fragments). Uses the same .pdata as
// the stack walk: a matching local image, else the dump's own. nullopt for a
// leaf function or when the unwind data is not available.
std::optional<std::uint64_t> FindFunctionStart(const MinidumpMemoryView& mem, std::uint64_t moduleBase, std::uint64_t pc);

// Adds the dump's export names for the session's virtual modules.

// Lazily adds the dump's export names only for virtual modules hit by pcs.
void EnsureDumpExportSymbolsForAddresses(
  const SymSession& session,
  const DumpImageData& images,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::unordered_set<std::uint64_t>& loadedVirtualBases,
  std::size_t maxFrames = 0);

ProcessExitInfo FindProcessExit(
  HANDLE process,
  const MinidumpMemoryView& mem,
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  const std::vector<earlier_exception::Frame>& exceptionFrames,
  const earlier_exception::ReadMemory& readStack,
  const AnalysisResult& out);

// The dump's memory-info stream entry for `address` (MiniDumpWithFullMemoryInfo
// lists free regions too): freed / reserved / not_executable / executable, or
// empty when the stream is missing or does not cover it.
std::string MemoryStateAt(void* dumpBase, std::uint64_t dumpSize, std::uint64_t address);

// Why a walk stopped. kWalkEnded and kNoProgress are DbgHelp's own end
// (normally the thread start); the others cut the stack short.
enum class StackWalkStop
{
  kWalkEnded,
  kNoProgress,
  kFrameLimit,
  kOutsideModules,  // the next caller address is in no loaded module
  kNonCode,         // the next caller address is data, not code
  kNoUnwind,        // the last frame has no unwind entry to find its caller
};

struct StackWalkEnd
{
  StackWalkStop stop = StackWalkStop::kWalkEnded;
  std::uint64_t address = 0;  // the rejected caller address, or the last frame for kNoUnwind
  // When the walk was cut short: the registers at the rejected caller address,
  // or the last frame's for kNoUnwind.
  CONTEXT caller{};
};

// The x64 unwind entry covering addr, from the sources the stack walk uses
// and in its order: a matching local image, the dump's own .pdata (ADR-0011),
// DbgHelp. nullptr for a leaf function, or when no source has the module's
// unwind data.
PVOID FindUnwindEntry(HANDLE process, const MinidumpMemoryView& mem, std::uint64_t addr);

std::vector<std::uint64_t> StackWalkAddrsForContext(
  HANDLE process,
  const MinidumpMemoryView& mem,
  const CONTEXT& inCtx,
  std::size_t maxFrames,
  StackWalkEnd* outEnd = nullptr,
  std::vector<std::uint64_t>* outSps = nullptr,
  std::vector<FrameRegisters>* outRegs = nullptr);

}  // namespace skydiag::dump_tool::internal::stackwalk_internal

namespace skydiag::dump_tool::internal::stackwalk {

// ThreadEntryHooks.h for a walk's pcs: which frames only wrap the thread's
// entry (all false for a walk that did not reach the thread start).
std::vector<bool> MarkThreadEntryHookPcs(
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  bool walkReachedThreadStart);

// ADR-0034: NoPluginOnCompleteWalk for a walk's pcs, with the marks
// MarkThreadEntryHookPcs gave them. An external program's module (an
// overlay's hook DLL) on the path counts as a plugin here.
bool CompleteWalkWithoutPluginFrames(
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  const std::vector<bool>& threadEntryHookMarks,
  bool walkReachedThreadStart);

// ADR-0039: the suspects of a crash that happened while the thread handled an
// earlier exception, whose dispatcher is pcs[dispatcherIndex]. The frames
// below the dispatcher (from the first exception's own place on, or that
// place alone, earlierAddress, when the walk ended at the dispatcher) are
// scored as a crash stack of their own, with the top suspect at Medium at
// most: whether that exception would have been handled is not known. Modules
// only above the dispatcher (the handler that crashed) follow at Low, scored
// below every one of them so a later sort keeps the order.
std::vector<SuspectItem> ComputeEarlierExceptionSuspects(
  const std::vector<minidump::ModuleInfo>& modules,
  const std::vector<std::uint64_t>& pcs,
  std::size_t dispatcherIndex,
  std::uint64_t earlierAddress,
  i18n::Language lang,
  bool walkReachedThreadStart);

}  // namespace skydiag::dump_tool::internal::stackwalk
