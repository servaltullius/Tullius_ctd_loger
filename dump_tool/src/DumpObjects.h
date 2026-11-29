#pragma once

#include <Windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "Analyzer.h"
#include "MinidumpUtil.h"

namespace skydiag::dump_tool {

namespace internal::stackwalk_internal {
struct MinidumpMemoryView;
}  // namespace internal::stackwalk_internal

// ADR-0010: the objects that the crash registers and the top of the crash
// stack point at, read back from the memory the helper added to the dump
// (shared/SkyrimDiagRtti.h). Dumps written before that, and memory the helper
// could not read, give fewer or no objects. Sorted by relevance, at most
// kMaxDumpObjects.
std::vector<DumpObject> ReadDumpObjects(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ThreadRecord>& threads,
  const std::vector<minidump::ModuleInfo>& modules,
  const CONTEXT& context,
  const internal::stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

inline constexpr std::size_t kMaxDumpObjects = 24;

// ADR-0033: the form whose FormID is formId, found through the game's FormID
// table (allFormsSlot: the address of TESForm::allForms) in the dump's own
// memory. nullopt when the dump does not hold that lookup: the helper found
// no such form, or wrote the dump before it looked FormIDs up.
std::optional<DumpObject> ReadDumpFormById(
  void* dumpBase,
  std::uint64_t dumpSize,
  const std::vector<minidump::ThreadRecord>& threads,
  const std::vector<minidump::ModuleInfo>& modules,
  std::uint64_t allFormsSlot,
  std::uint32_t formId,
  const internal::stackwalk_internal::MinidumpMemoryView* sharedDumpMemory = nullptr);

// RBX: Character "Lydia" [0xFEAD081B] Skyrim.esm -> MyMod.esp (base TESNPC
// [0x000A2C94] Skyrim.esm), or for other objects
// "RCX: BSFadeNode (SkyrimSE.exe)". Language-neutral.
std::wstring DescribeDumpObject(const DumpObject& object);

// The first form among `objects` (most relevant first); null when none is.
const DumpObject* FirstFormObject(const std::vector<DumpObject>& objects);

// Character "Lydia" (FormID 0xFEAD081B, Skyrim.esm -> MyMod.esp): a form
// without its location. A form no plugin defines (made at runtime) names its
// base object instead: (FormID 0xFF0036F8, base TESNPC 0x000A2C94 Skyrim.esm).
// Language-neutral.
std::wstring DescribeDumpObjectTarget(const DumpObject& object);

// ADR-0010 addendum (2026-10-22): the thread a freeze verdict is about (the
// engine_spin_nan thread, the lock owner of a lock-owner wait, else the game
// thread the main thread waited for), the most relevant form it held, and the
// clue "멈춘 계산이 다루던 대상: ..." naming that form; 0 / null / empty when
// there is none. A clue only: it names no mod as the cause.
std::uint32_t FreezeVerdictThreadId(const AnalysisResult& r);
const DumpObject* FreezeVerdictForm(const AnalysisResult& r);
std::wstring FreezeTargetObjectClue(const AnalysisResult& r, bool en);

}  // namespace skydiag::dump_tool
