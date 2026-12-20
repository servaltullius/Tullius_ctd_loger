#pragma once

#include <cstdlib>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <span>
#include <sstream>
#include <string>

namespace skydiag::tests::source_guard {

inline std::string NormalizeNewlines(std::string text)
{
  std::string normalized;
  normalized.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
      continue;
    }
    normalized.push_back(text[i]);
  }
  return normalized;
}

inline std::filesystem::path ProjectRoot()
{
  const char* root = std::getenv("SKYDIAG_PROJECT_ROOT");
  if (root && *root) {
    return std::filesystem::path(root);
  }
  return std::filesystem::path(__FILE__).parent_path().parent_path();
}

inline std::string ReadAllText(const std::filesystem::path& path)
{
  std::ifstream in(path, std::ios::in | std::ios::binary);
  assert(in && "Failed to open file");
  std::ostringstream ss;
  ss << in.rdbuf();
  return NormalizeNewlines(ss.str());
}

inline std::string ReadConcatenatedText(std::initializer_list<std::filesystem::path> paths)
{
  std::ostringstream ss;
  for (const auto& path : paths) {
    ss << ReadAllText(path);
  }
  return ss.str();
}

inline bool TryReadAllText(const std::filesystem::path& path, std::string* out)
{
  if (out) {
    out->clear();
  }

  std::ifstream in(path, std::ios::in | std::ios::binary);
  if (!in) {
    return false;
  }

  std::ostringstream ss;
  ss << in.rdbuf();
  if (out) {
    *out = NormalizeNewlines(ss.str());
  }
  return true;
}

inline std::span<const wchar_t* const> SplitSourceParts(const std::wstring& name)
{
  static constexpr const wchar_t* analyzer[] = {
    L"Analyzer.CaptureInputs.cpp", L"Analyzer.History.cpp",
  };
  static constexpr const wchar_t* outputWriter[] = {
    L"OutputWriter.Summary.cpp", L"OutputWriter.Candidates.cpp", L"OutputWriter.Report.cpp",
  };
  static constexpr const wchar_t* evidence[] = {
    L"EvidenceBuilderEvidence.Context.cpp", L"EvidenceBuilderEvidence.Crash.cpp", L"EvidenceBuilderEvidence.Freeze.cpp",
  };
  static constexpr const wchar_t* helperMain[] = {
    L"HelperMain.Startup.cpp", L"HelperMain.ExitDrain.cpp", L"HelperMain.Process.cpp", L"HelperMain.Exit.cpp",
    L"HelperMain.Loop.cpp",
  };
  static constexpr const wchar_t* pluginMain[] = {
    // The header goes last: ExtractFunctionBody takes the first match, which
    // must stay the definition, not the header's declaration.
    L"PluginConfig.cpp", L"PluginLog.cpp", L"HelperLauncher.cpp", L"PluginMainInternal.h",
  };
  static constexpr const wchar_t* pluginScanner[] = {
    L"PluginScanner.Mo2.cpp", L"PluginScanner.Process.cpp",
  };
  static constexpr const wchar_t* crashLoggerParseCore[] = {
    L"CrashLoggerParseCorePriv.h", L"CrashLoggerParseFiles.cpp", L"CrashLoggerParseFrames.cpp", L"CrashLoggerParseObjects.cpp",
  };
  static constexpr const wchar_t* faultInstruction[] = {
    L"X64Decode.cpp", L"FaultInstructionText.cpp", L"FaultInstructionPriv.h",
  };
  static constexpr const wchar_t* quickAnswer[] = {
    L"EvidenceBuilderQuickAnswerLead.h", L"EvidenceBuilderQuickAnswer.Text.cpp",
  };
  static constexpr const wchar_t* evidenceUtil[] = {
    L"EvidenceBuilderUtil.Timeline.cpp",
  };
  if (name == L"Analyzer.cpp") {
    return analyzer;
  }
  if (name == L"OutputWriter.cpp") {
    return outputWriter;
  }
  if (name == L"EvidenceBuilderEvidence.cpp") {
    return evidence;
  }
  if (name == L"CrashLoggerParseCore.cpp") {
    return crashLoggerParseCore;
  }
  if (name == L"FaultInstruction.cpp") {
    return faultInstruction;
  }
  if (name == L"EvidenceBuilderQuickAnswer.cpp") {
    return quickAnswer;
  }
  if (name == L"EvidenceBuilderUtil.cpp") {
    return evidenceUtil;
  }
  if (name == L"main.cpp") {
    return helperMain;
  }
  if (name == L"PluginMain.cpp") {
    return pluginMain;
  }
  if (name == L"PluginScanner.cpp") {
    return pluginScanner;
  }
  return {};
}

inline std::string ReadSplitAwareText(const std::filesystem::path& path)
{
  std::ostringstream ss;
  ss << ReadAllText(path);

  const auto dir = path.parent_path();
  for (const auto* part : SplitSourceParts(path.filename().wstring())) {
    ss << ReadAllText(dir / part);
  }
  return ss.str();
}

inline bool TryReadSplitAwareText(const std::filesystem::path& path, std::string* out)
{
  std::ostringstream ss;
  std::string chunk;
  if (!TryReadAllText(path, &chunk)) {
    return false;
  }
  ss << chunk;

  const auto dir = path.parent_path();
  for (const auto* part : SplitSourceParts(path.filename().wstring())) {
    if (!TryReadAllText(dir / part, &chunk)) {
      return false;
    }
    ss << chunk;
  }

  if (out) {
    *out = ss.str();
  }

  return true;
}

inline std::string ReadProjectText(const std::filesystem::path& relativePath)
{
  return ReadSplitAwareText(ProjectRoot() / relativePath);
}

inline std::string ReadProjectConcatenatedText(std::initializer_list<std::filesystem::path> relativePaths)
{
  std::ostringstream ss;
  for (const auto& relativePath : relativePaths) {
    ss << ReadProjectText(relativePath);
  }
  return ss.str();
}

inline void AssertContains(const std::string& haystack, const char* needle, const char* message)
{
  assert(haystack.find(needle) != std::string::npos && message);
}

inline std::string ExtractFunctionBody(const std::string& source, const char* signature)
{
  const auto sigPos = source.find(signature);
  assert(sigPos != std::string::npos && "Function signature not found");

  const auto bracePos = source.find('{', sigPos);
  assert(bracePos != std::string::npos && "Function body start not found");

  bool inLineComment = false;
  bool inBlockComment = false;
  bool inString = false;
  bool inChar = false;
  bool escaping = false;
  std::size_t i = bracePos + 1;
  int depth = 1;
  for (; i < source.size(); ++i) {
    const char c = source[i];
    const char next = (i + 1 < source.size()) ? source[i + 1] : '\0';

    if (inLineComment) {
      if (c == '\n') {
        inLineComment = false;
      }
      continue;
    }
    if (inBlockComment) {
      if (c == '*' && next == '/') {
        inBlockComment = false;
        ++i;
      }
      continue;
    }
    if (inString) {
      if (escaping) {
        escaping = false;
      } else if (c == '\\') {
        escaping = true;
      } else if (c == '"') {
        inString = false;
      }
      continue;
    }
    if (inChar) {
      if (escaping) {
        escaping = false;
      } else if (c == '\\') {
        escaping = true;
      } else if (c == '\'') {
        inChar = false;
      }
      continue;
    }

    if (c == '/' && next == '/') {
      inLineComment = true;
      ++i;
      continue;
    }
    if (c == '/' && next == '*') {
      inBlockComment = true;
      ++i;
      continue;
    }
    if (c == '"') {
      inString = true;
      continue;
    }
    if (c == '\'') {
      inChar = true;
      continue;
    }
    if (c == '{') {
      ++depth;
      continue;
    }
    if (c == '}') {
      --depth;
      if (depth == 0) {
        return source.substr(bracePos + 1, i - bracePos - 1);
      }
    }
  }

  assert(false && "Function body end not found");
  return {};
}

// A function body with the bodies of the steps it calls placed right after
// their first call, so ordering checks still read one flow after a step moves
// into its own function. Each step is given by its definition up to the "("
// ("void ReleaseFilteredCrashDump("); the call is the name after the last space.
inline std::string ExtractFunctionFlow(
  const std::string& source,
  const char* signature,
  std::initializer_list<const char*> stepDefinitions)
{
  std::string flow = ExtractFunctionBody(source, signature);
  for (const char* definition : stepDefinitions) {
    const std::string def(definition);
    const std::string call = def.substr(def.find_last_of(' ') + 1);
    const auto callPos = flow.find(call);
    assert(callPos != std::string::npos && "Step is not called from the function");
    flow.insert(callPos + call.size(), "/*step*/" + ExtractFunctionBody(source, definition) + "/*end step*/");
  }
  return flow;
}

inline void AssertOrdered(const std::string& haystack, const char* first, const char* second, const char* message)
{
  const auto firstPos = haystack.find(first);
  const auto secondPos =
    firstPos == std::string::npos
    ? std::string::npos
    : haystack.find(second, firstPos + std::char_traits<char>::length(first));
  assert(firstPos != std::string::npos && secondPos != std::string::npos && message);
  assert(firstPos < secondPos && message);
}

}  // namespace skydiag::tests::source_guard
