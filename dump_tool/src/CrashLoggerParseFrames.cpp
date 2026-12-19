#include "CrashLoggerParseCore.h"
#include "CrashLoggerParseCorePriv.h"
#include "AnalyzerScoringPolicy.h"
#include "ThreadEntryHooks.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <unordered_map>

namespace skydiag::dump_tool {
namespace crashlogger_core {

using detail::FindCaseInsensitiveAscii;
using detail::NextLineAscii;

std::optional<std::string_view> TryExtractModulePlusOffsetTokenAscii(std::string_view line)
{
  auto pos = FindCaseInsensitiveAscii(line, ".dll+");
  std::size_t plusLen = 5;
  if (pos == std::string_view::npos) {
    pos = FindCaseInsensitiveAscii(line, ".exe+");
  }
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }

  std::size_t start = pos;
  while (start > 0) {
    const char c = line[start - 1];
    if (c == ' ' || c == '\t') {
      break;
    }
    start--;
  }

  std::size_t end = pos + plusLen;
  while (end < line.size()) {
    const unsigned char c = static_cast<unsigned char>(line[end]);
    if (!std::isxdigit(c)) {
      break;
    }
    end++;
  }

  if (end <= start) {
    return std::nullopt;
  }
  return line.substr(start, end - start);
}

namespace {

bool IsModuleTokenCharAscii(char c)
{
  const unsigned char uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) || c == '.' || c == '_' || c == '-';
}

bool EndsWithCaseInsensitiveAscii(std::string_view s, std::string_view suffix)
{
  if (s.size() < suffix.size()) {
    return false;
  }
  return EqualsCaseInsensitiveAscii(s.substr(s.size() - suffix.size()), suffix);
}

std::string_view ExtractModuleFilenameAscii(std::string_view module)
{
  const auto pos = module.find_last_of("\\/:");
  if (pos == std::string_view::npos || pos + 1 >= module.size()) {
    return module;
  }
  return module.substr(pos + 1);
}

std::optional<std::string_view> TryExtractBareModuleTokenAscii(std::string_view line)
{
  for (std::size_t i = 0; i < line.size();) {
    if (!IsModuleTokenCharAscii(line[i])) {
      i++;
      continue;
    }

    std::size_t end = i + 1;
    while (end < line.size() && IsModuleTokenCharAscii(line[end])) {
      end++;
    }

    const std::string_view token = line.substr(i, end - i);
    if (EndsWithCaseInsensitiveAscii(token, ".dll") || EndsWithCaseInsensitiveAscii(token, ".exe")) {
      return token;
    }
    i = end;
  }

  return std::nullopt;
}

std::optional<std::string> TryExtractModuleNameFromLineAscii(std::string_view line)
{
  if (auto tokOpt = TryExtractModulePlusOffsetTokenAscii(line)) {
    const auto plus = tokOpt->find('+');
    if (plus != std::string_view::npos && plus > 0) {
      const std::string_view module = ExtractModuleFilenameAscii(tokOpt->substr(0, plus));
      return std::string(module);
    }
  }

  if (auto tokOpt = TryExtractBareModuleTokenAscii(line)) {
    const std::string_view module = ExtractModuleFilenameAscii(*tokOpt);
    return std::string(module);
  }

  return std::nullopt;
}

// The address written right before the module+offset token
// ("[ 0] 0x7FF612340001 d3d11.dll+0012345", "at 0x7FF612345678 d3d11.dll+..."),
// or 0.
std::uint64_t TryExtractFrameAddressAscii(std::string_view line)
{
  const auto token = TryExtractModulePlusOffsetTokenAscii(line);
  if (!token) {
    return 0;
  }
  std::size_t end = static_cast<std::size_t>(token->data() - line.data());
  while (end > 0 && (line[end - 1] == ' ' || line[end - 1] == '\t')) {
    end--;
  }
  std::size_t start = end;
  while (start > 0 && std::isxdigit(static_cast<unsigned char>(line[start - 1]))) {
    start--;
  }
  if (start == end || start < 2 || line[start - 2] != '0' || (line[start - 1] != 'x' && line[start - 1] != 'X')) {
    return 0;
  }
  std::uint64_t address = 0;
  const auto [ptr, ec] = std::from_chars(line.data() + start, line.data() + end, address, 16);
  return (ec == std::errc{} && ptr == line.data() + end) ? address : 0;
}

bool IsCrashLoggerProbableSectionTerminator(std::string_view line)
{
  const std::string_view trimmed = TrimAscii(line);
  if (trimmed.empty()) {
    return true;
  }

  return EqualsCaseInsensitiveAscii(trimmed, "REGISTERS:") ||
         EqualsCaseInsensitiveAscii(trimmed, "MODULES:") ||
         EqualsCaseInsensitiveAscii(trimmed, "POSSIBLE RELEVANT OBJECTS:") ||
         EqualsCaseInsensitiveAscii(trimmed, "C++ EXCEPTION:");
}

bool IsCrashLoggerMixedCallstackHeaderAscii(std::string_view line)
{
  const std::string_view trimmed = TrimAscii(line);
  return ContainsCaseInsensitiveAscii(trimmed, "call stack") &&
         ContainsCaseInsensitiveAscii(trimmed, "[p]robable") &&
         ContainsCaseInsensitiveAscii(trimmed, "[s]tack scan");
}

bool IsCrashLoggerProbableCallstackHeaderAscii(std::string_view line)
{
  return ContainsCaseInsensitiveAscii(line, "probable call stack") ||
         IsCrashLoggerMixedCallstackHeaderAscii(line);
}

bool IsCrashLoggerMixedProbableRowAscii(std::string_view line)
{
  return ContainsCaseInsensitiveAscii(TrimAscii(line), "[p]");
}

bool IsCrashLoggerDirectFaultLineAscii(std::string_view line)
{
  const std::string_view trimmed = TrimAscii(line);
  if (trimmed.empty()) {
    return false;
  }

  if (ContainsCaseInsensitiveAscii(trimmed, "unhandled exception")) {
    return true;
  }

  return StartsWithCaseInsensitiveAscii(trimmed, "fault module:") ||
         StartsWithCaseInsensitiveAscii(trimmed, "fault module name:") ||
         StartsWithCaseInsensitiveAscii(trimmed, "fault module path:") ||
         StartsWithCaseInsensitiveAscii(trimmed, "faulting module:") ||
         StartsWithCaseInsensitiveAscii(trimmed, "faulting module name:") ||
         StartsWithCaseInsensitiveAscii(trimmed, "faulting module path:");
}

bool IsCrashLoggerThreadDumpHeaderLineAscii(std::string_view line)
{
  const std::string_view trimmed = TrimAscii(line);
  if (EqualsCaseInsensitiveAscii(trimmed, "THREAD DUMP")) {
    return true;
  }

  if (!StartsWithCaseInsensitiveAscii(trimmed, "THREAD DUMP (")) {
    return false;
  }

  return trimmed.size() > std::string_view("THREAD DUMP ()").size() &&
         trimmed.back() == ')';
}

bool HasCrashLoggerThreadDumpHeaderAscii(std::string_view logUtf8)
{
  std::string_view remaining = logUtf8;
  std::string_view line;
  while (NextLineAscii(remaining, line)) {
    if (IsCrashLoggerThreadDumpHeaderLineAscii(line)) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool IsCrashLoggerThreadDumpLogAscii(std::string_view logUtf8)
{
  return HasCrashLoggerThreadDumpHeaderAscii(logUtf8);
}

CrashLoggerThreadDumpProgress ParseCrashLoggerThreadDumpProgressAscii(std::string_view logUtf8)
{
  CrashLoggerThreadDumpProgress progress{};
  std::string_view raw;
  while (NextLineAscii(logUtf8, raw)) {
    const std::string_view line = TrimAscii(raw);
    if (!progress.is_thread_dump) {
      progress.is_thread_dump = IsCrashLoggerThreadDumpHeaderLineAscii(line);
      continue;
    }
    if (StartsWithCaseInsensitiveAscii(line, "===== THREAD ")) {
      ++progress.thread_records;
      if (ContainsCaseInsensitiveAscii(line, "[CURRENT THREAD]")) {
        progress.has_current_thread = true;
        constexpr std::string_view kId = "(ID: ";
        const auto id = FindCaseInsensitiveAscii(line, kId);
        if (id != std::string_view::npos) {
          const auto value = line.substr(id + kId.size());
          const auto close = value.find(')');
          if (close != std::string_view::npos) {
            std::uint32_t tid = 0;
            const auto* const begin = value.data();
            const auto* const end = begin + close;
            const auto parsed = std::from_chars(begin, end, tid);
            if (parsed.ec == std::errc{} && parsed.ptr == end) {
              progress.current_thread_id = tid;
            }
          }
        }
      }
      continue;
    }
    constexpr std::string_view kTotal = "Total Threads:";
    if (progress.thread_records == 0u && StartsWithCaseInsensitiveAscii(line, kTotal)) {
      const std::string_view value = TrimAscii(line.substr(kTotal.size()));
      std::uint32_t total = 0;
      bool digits = !value.empty();
      for (const char ch : value) {
        if (ch < '0' || ch > '9' || total > 100'000u) {
          digits = false;
          break;
        }
        total = total * 10u + static_cast<std::uint32_t>(ch - '0');
      }
      if (digits) {
        progress.total_threads = total;
      }
    }
  }
  return progress;
}

std::optional<CrashLoggerCppExceptionDetails> ParseCrashLoggerCppExceptionDetailsAscii(std::string_view logUtf8)
{
  std::string_view remaining = logUtf8;
  std::string_view line;

  bool inBlock = false;
  CrashLoggerCppExceptionDetails out{};
  bool gotAny = false;

  while (NextLineAscii(remaining, line)) {

    if (!inBlock) {
      if (ContainsCaseInsensitiveAscii(line, "c++ exception:")) {
        inBlock = true;
      }
      continue;
    }

    if (line.empty()) {
      break;
    }

    const char c0 = line.empty() ? '\0' : line[0];
    if (c0 != '\t' && c0 != ' ') {
      break;
    }

    const std::string_view trimmed = TrimLeftAscii(line);

    auto tryField = [&](std::string_view key, std::string& dst) {
      if (!StartsWithCaseInsensitiveAscii(trimmed, key)) {
        return false;
      }
      const std::string_view v = TrimAscii(trimmed.substr(key.size()));
      dst.assign(v.begin(), v.end());
      gotAny = true;
      return true;
    };

    if (tryField("Type:", out.type)) {
      continue;
    }
    if (tryField("Info:", out.info)) {
      continue;
    }
    if (tryField("Throw Location:", out.throw_location)) {
      continue;
    }
    if (tryField("Module:", out.module)) {
      continue;
    }
  }

  if (!gotAny) {
    return std::nullopt;
  }
  return out;
}

// Restrict the fallback to simple reads with a single base. The caller
// also checks the exception record and the actual dump register value.
std::string NullReadBaseAscii(std::string_view instruction, std::uint64_t readAddress)
{
  if (!readAddress || readAddress >= 0x10000) return {};
  const auto text = AsciiLower(TrimAscii(instruction.substr(0, instruction.find('|'))));
  const auto open = text.find('[');
  const auto close = text.find(']');
  if (open == text.npos || close == text.npos || close <= open) return {};
  const auto prefix = std::string_view(text).substr(0, open);
  const auto tail = std::string_view(text).substr(close + 1);
  if (prefix == "cmp byte ptr " || prefix == "cmp dword ptr " || prefix == "cmp qword ptr ") {
    if (!tail.starts_with(", 0x") || tail.size() <= 4 || tail.find_first_not_of("0123456789abcdef", 4) != tail.npos) return {};
  } else if (!tail.empty() || (prefix != "mov rax, " && prefix != "mov rbx, " &&
             prefix != "mov rcx, " && prefix != "mov rdx, " && prefix != "mov rsi, " && prefix != "mov rdi, ")) {
    return {};
  }
  const auto operand = std::string_view(text).substr(open + 1, close - open - 1);
  if (!operand.starts_with("rax+0x") && !operand.starts_with("rcx+0x")) return {};
  std::uint64_t offset = 0;
  const auto end = operand.data() + operand.size();
  const auto [ptr, ec] = std::from_chars(operand.data() + 6, end, offset, 16);
  return ec == std::errc{} && ptr == end && offset == readAddress ? std::string(operand.substr(0, 3)) : std::string{};
}

// Only the qualified name in the symbol field of a probable frame. Ignore
// the source path, argument types, decorated name and parameter annotations.
static std::string FrameFunction(std::string_view line)
{
  const auto pipe = line.find('|');
  if (pipe == line.npos || line.size() > 4096) return {};
  auto field = TrimAscii(line.substr(pipe + 1));
  field = field.substr(0, field.find('|'));
  const auto open = field.find('(');
  if (open == field.npos) return {};
  const auto prefix = TrimAscii(field.substr(0, open));
  // Blanks within a template argument do not separate the return type.
  const auto space = prefix.find_last_of(" \t", prefix.find('<'));
  const auto name = prefix.substr(space == prefix.npos ? 0 : space + 1);
  if (name.size() > 256 || name.find("::") == name.npos ||
      name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:<>,~ ") != name.npos) {
    return {};
  }
  return std::string(name);
}

CrashLoggerFrameSignals ParseCrashLoggerFrameSignalsAscii(std::string_view logUtf8)
{
  return ParseCrashLoggerFrameSignalsAscii(logUtf8, CrashLoggerSystemNamedModFn{});
}

CrashLoggerFrameSignals ParseCrashLoggerFrameSignalsAscii(
  std::string_view logUtf8,
  const CrashLoggerSystemNamedModFn& isSystemNamedMod)
{
  CrashLoggerFrameSignals out{};
  if (logUtf8.empty()) {
    return out;
  }
  // A frame named like a Windows DLL in a mod's copy (ENB/ReShade d3d11.dll,
  // OptiScaler winmm.dll, version.dll, ...) is a plugin frame (review H4).
  // Ask the caller for any non-game module, not only IsSystemishModuleAsciiLower:
  // proxies like winmm.dll also load System32's copy, so Analyzer's name-based
  // system-path check would otherwise reject every frame of that name.
  const auto inSystemNamedMod = [&](std::string_view lineText, const std::string& module) {
    return isSystemNamedMod && !IsGameExeModuleAsciiLower(AsciiLower(module)) &&
           isSystemNamedMod(module, TryExtractFrameAddressAscii(lineText));
  };

  std::string_view remaining = logUtf8;
  std::string_view line;
  bool inProbableCallStack = false;
  bool mixedProbableRows = false;
  bool allowDirectFaultScan = true;
  std::vector<StackFrameKind> rowKinds;  // every probable call-stack row
  std::vector<std::size_t> moduleRows;   // the row of each probable_modules_in_order entry

  while (NextLineAscii(remaining, line)) {

    if (allowDirectFaultScan &&
        out.direct_fault_module.empty() &&
        IsCrashLoggerDirectFaultLineAscii(line)) {
      if (auto module = TryExtractModuleNameFromLineAscii(line)) {
        out.direct_fault_module = *module;
        out.direct_fault_in_system_named_mod = inSystemNamedMod(line, *module);
      }
    }

    if (!inProbableCallStack) {
      if (IsCrashLoggerProbableCallstackHeaderAscii(line)) {
        inProbableCallStack = true;
        mixedProbableRows = IsCrashLoggerMixedCallstackHeaderAscii(line);
        allowDirectFaultScan = false;
      }
      continue;
    }

    if (IsCrashLoggerProbableSectionTerminator(line)) {
      break;
    }

    if (mixedProbableRows && !IsCrashLoggerMixedProbableRowAscii(line)) {
      continue;
    }

    if (auto module = TryExtractModuleNameFromLineAscii(line)) {
      if (rowKinds.size() < 32) {
        out.probable_frames.push_back({ TryExtractFrameAddressAscii(line), *module, FrameFunction(line) });
      }
      out.probable_modules_in_order.push_back(*module);
      const std::string moduleLower = AsciiLower(*module);
      const bool systemNamedMod = inSystemNamedMod(line, *module);
      out.probable_frame_in_system_named_mod.push_back(systemNamedMod);
      moduleRows.push_back(rowKinds.size());
      rowKinds.push_back(
        (IsSystemishModuleAsciiLower(moduleLower) && !systemNamedMod) ? StackFrameKind::kSystem
        : IsGameExeModuleAsciiLower(moduleLower)                      ? StackFrameKind::kGame
                                                                      : StackFrameKind::kPlugin);
    } else if (const auto trimmed = TrimAscii(line); !trimmed.empty() && trimmed.front() == '[') {
      // A frame in no module (JIT code, a freed DLL) keeps its place, so the
      // frames around it are not taken as adjacent (ThreadEntryHooks.h).
      if (rowKinds.size() < 32) out.probable_frames.emplace_back();
      rowKinds.push_back(StackFrameKind::kUnknown);
    }
  }

  // Marked per call-stack row, then kept for the rows that name a module. The
  // shape only means "thread entry" when the stack reaches the thread start
  // (RtlUserThreadStart in ntdll.dll); a stack Crash Logger cut short in some
  // other system DLL proves nothing about what lies below it.
  const bool reachesThreadStart = !rowKinds.empty() && !moduleRows.empty() &&
                                  moduleRows.back() == rowKinds.size() - 1 &&
                                  AsciiLower(out.probable_modules_in_order.back()) == "ntdll.dll";
  const auto rowMarked = reachesThreadStart ? MarkThreadEntryHookFrames(rowKinds)
                                            : std::vector<bool>(rowKinds.size(), false);
  std::vector<StackFrameKind> kinds;
  kinds.reserve(moduleRows.size());
  out.probable_frame_is_thread_entry_hook.reserve(moduleRows.size());
  for (const auto row : moduleRows) {
    kinds.push_back(rowKinds[row]);
    out.probable_frame_is_thread_entry_hook.push_back(rowMarked[row]);
  }
  out.thread_entry_hook_modules =
    ThreadEntryHookOnlyModules(out.probable_modules_in_order, out.probable_frame_is_thread_entry_hook);

  out.probable_frame_depths = moduleRows;
  for (std::size_t i = 0; i < out.probable_modules_in_order.size(); ++i) {
    if (kinds[i] == StackFrameKind::kPlugin && !out.probable_frame_is_thread_entry_hook[i]) {
      out.first_actionable_probable_module = out.probable_modules_in_order[i];
      out.first_actionable_probable_depth = moduleRows[i];
      out.first_actionable_probable_in_system_named_mod = out.probable_frame_in_system_named_mod[i];
      break;
    }
  }

  std::string currentLower;
  std::string currentModule;
  bool currentInSystemNamedMod = false;
  std::uint32_t currentLength = 0;
  std::size_t currentStartDepth = 0;
  std::size_t prevRow = 0;
  bool hasPrevRow = false;
  for (std::size_t i = 0; i < out.probable_modules_in_order.size(); ++i) {
    const auto& module = out.probable_modules_in_order[i];
    // A thread-entry hook is no streak (the Analyzer promotes this one), nor
    // is a run of game or Windows frames: it can never be promoted, and as
    // the longest run it hid the plugin's (a game frame ends a plugin's run,
    // as in BuildNormalizedCrashLoggerFrameSignals).
    if (out.probable_frame_is_thread_entry_hook[i] || kinds[i] != StackFrameKind::kPlugin) {
      currentLower.clear();
      currentModule.clear();
      currentLength = 0;
      currentStartDepth = 0;
      hasPrevRow = false;
      continue;
    }
    // The mod's copy and the Windows DLL of the same name are no one streak,
    // and moduleless frames between two plugin rows also break adjacency.
    const bool inMod = out.probable_frame_in_system_named_mod[i];
    const std::string moduleLower = AsciiLower(module);
    const std::size_t row = moduleRows[i];
    if (moduleLower == currentLower && inMod == currentInSystemNamedMod &&
        hasPrevRow && row == prevRow + 1u) {
      currentLength++;
    } else {
      currentLower = moduleLower;
      currentModule = module;
      currentInSystemNamedMod = inMod;
      currentLength = 1;
      currentStartDepth = row;
    }
    prevRow = row;
    hasPrevRow = true;

    if (currentLength > out.probable_streak_length) {
      out.probable_streak_length = currentLength;
      out.probable_streak_module = currentModule;
      out.probable_streak_start_depth = currentStartDepth;
      out.probable_streak_in_system_named_mod = currentInSystemNamedMod;
    }
  }

  return out;
}

namespace {

std::vector<std::string> RankTopModules(
  const std::unordered_map<std::string, std::uint32_t>& freq,
  std::unordered_map<std::string, std::size_t>& firstSeen)
{
  struct Row
  {
    std::string moduleLower;
    std::uint32_t count = 0;
    std::size_t first = 0;
  };

  std::vector<Row> rows;
  rows.reserve(freq.size());
  for (const auto& [k, v] : freq) {
    rows.push_back(Row{ k, v, firstSeen[k] });
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    if (a.count != b.count) {
      return a.count > b.count;
    }
    return a.first < b.first;
  });

  std::vector<std::string> out;
  out.reserve(std::min<std::size_t>(rows.size(), 8));
  for (const auto& row : rows) {
    out.push_back(row.moduleLower);
    if (out.size() >= 8) {
      break;
    }
  }

  return out;
}

}  // namespace

std::vector<std::string> ParseCrashLoggerFrameTopModulesAsciiLower(std::string_view logUtf8)
{
  std::unordered_map<std::string, std::uint32_t> freq;
  std::unordered_map<std::string, std::size_t> firstSeen;  // ties keep stack order
  const auto signals = ParseCrashLoggerFrameSignalsAscii(logUtf8);
  for (std::size_t i = 0; i < signals.probable_modules_in_order.size(); ++i) {
    const auto& module = signals.probable_modules_in_order[i];
    const std::string moduleLower = AsciiLower(module);
    if (IsSystemishModuleAsciiLower(moduleLower) || IsGameExeModuleAsciiLower(moduleLower) ||
        signals.probable_frame_is_thread_entry_hook[i]) {
      continue;
    }
    const std::size_t depth = i < signals.probable_frame_depths.size() ? signals.probable_frame_depths[i] : i;
    firstSeen.emplace(moduleLower, firstSeen.size());
    freq[moduleLower] += internal::policy::CallstackFrameWeight(depth);
  }

  return RankTopModules(freq, firstSeen);
}

std::vector<std::string> ParseCrashLoggerTopModulesAsciiLower(std::string_view logUtf8)
{
  const bool isThreadDump = HasCrashLoggerThreadDumpHeaderAscii(logUtf8);
  if (!isThreadDump) {
    return ParseCrashLoggerFrameTopModulesAsciiLower(logUtf8);
  }

  std::unordered_map<std::string, std::uint32_t> freq;
  std::unordered_map<std::string, std::size_t> firstSeen;  // ties keep stack order
  std::string_view remaining = logUtf8;
  std::string_view line;

  bool inThreadCallstack = false;

  while (NextLineAscii(remaining, line)) {

    if (!inThreadCallstack) {
      if (EqualsCaseInsensitiveAscii(TrimAscii(line), "CALLSTACK:")) {
        inThreadCallstack = true;
      }
      continue;
    }

    if (line.empty()) {
      inThreadCallstack = false;
      continue;
    }
    if (!line.empty() && line[0] == '=') {
      inThreadCallstack = false;
      continue;
    }

    auto moduleOpt = TryExtractModuleNameFromLineAscii(line);
    if (!moduleOpt) {
      continue;
    }
    const std::string moduleLower = AsciiLower(*moduleOpt);
    if (IsSystemishModuleAsciiLower(moduleLower) || IsGameExeModuleAsciiLower(moduleLower)) {
      continue;
    }
    firstSeen.emplace(moduleLower, firstSeen.size());
    freq[moduleLower] += 1;
  }

  return RankTopModules(freq, firstSeen);
}

}  // namespace crashlogger_core
}  // namespace skydiag::dump_tool
