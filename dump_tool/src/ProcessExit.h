#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "Analyzer.h"
#include "MinidumpUtil.h"

namespace skydiag::dump_tool::internal {

struct ProcessExitFrame
{
  enum class ModuleKind { kUnknown, kSystem, kGame, kMod };
  enum class ExitFunction { kNone, kLdrShutdownProcess, kRtlExitUserProcess };

  ModuleKind module_kind = ModuleKind::kUnknown;
  std::wstring_view module;
  std::wstring_view mod;
  ExitFunction exit_function = ExitFunction::kNone;
  bool exception_handler = false;
};

ProcessExitFrame::ModuleKind ProcessExitModuleKind(const minidump::ModuleInfo& module);

ProcessExitFrame::ExitFunction IdentifyProcessExitFunction(
  std::optional<std::uint64_t> unwindStart,
  std::uint64_t ldrShutdownProcess,
  std::uint64_t rtlExitUserProcess);

bool CanClassifyProcessExit(const AnalysisResult& r, std::uint32_t walkTid,
                            bool completeExceptionWalk, bool foundEarlierException);
ProcessExitInfo ClassifyProcessExit(std::span<const ProcessExitFrame> frames, const AnalysisResult& r);
std::string_view ProcessExitInitiatorId(ProcessExitInfo::Initiator initiator);

}  // namespace skydiag::dump_tool::internal
