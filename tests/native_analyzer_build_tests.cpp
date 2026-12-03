// ADR-0020: the viewer asks its analyzer DLL for the build id and compares it
// with the one in saved summaries. A missing or renamed export would not fail
// in the viewer (it falls back to comparing versions), so this pins it.
#include "AnalyzerBuild.h"

#include "SourceGuardTestUtils.h"

#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

void Require(bool condition, const char* message)
{
  if (!condition) {
    std::fprintf(stderr, "FAILED: %s\n", message);
    std::exit(1);
  }
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  Require(argc == 2, "usage: <path to SkyrimDiagDumpToolNative.dll>");
  const HMODULE dll = LoadLibraryW(argv[1]);
  Require(dll != nullptr, "the analyzer DLL loads");
  const auto build = reinterpret_cast<const char*(__stdcall*)()>(GetProcAddress(dll, "SkyrimDiagAnalyzerBuild"));
  Require(build != nullptr, "the analyzer DLL exports SkyrimDiagAnalyzerBuild");

  // The CLI links the same library as this test, so its summaries carry this.
  const std::string id = skydiag::dump_tool::AnalyzerBuild();
  Require(id.size() == 16 && id.find_first_not_of("0123456789abcdef") == std::string::npos, "a 16-digit hex id");
  Require(id == build(), "the DLL and the summary writer report the same id");
  FreeLibrary(dll);

  const auto bridge = skydiag::tests::source_guard::ReadAllText(
    std::filesystem::path(__FILE__).parent_path().parent_path() / "dump_tool_winui" / "NativeAnalyzerBridge.cs");
  Require(bridge.find("EntryPoint = \"SkyrimDiagAnalyzerBuild\"") != std::string::npos, "the viewer calls that export");
  std::puts("native_analyzer_build_tests: OK");
  return 0;
}
