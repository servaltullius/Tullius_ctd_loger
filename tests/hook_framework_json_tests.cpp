#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>

#include "SourceGuardTestUtils.h"

using skydiag::tests::source_guard::ReadAllText;
using skydiag::tests::source_guard::ReadSplitAwareText;

static void TestJsonFileExists()
{
  const char* root = std::getenv("SKYDIAG_PROJECT_ROOT");
  assert(root && "SKYDIAG_PROJECT_ROOT must be set");

  const std::filesystem::path p = std::filesystem::path(root) / "dump_tool" / "data" / "hook_frameworks.json";
  assert(std::filesystem::exists(p) && "hook_frameworks.json must exist");
}

static void TestKnownDllsPresent()
{
  const char* root = std::getenv("SKYDIAG_PROJECT_ROOT");
  assert(root && "SKYDIAG_PROJECT_ROOT must be set");

  const std::filesystem::path p = std::filesystem::path(root) / "dump_tool" / "data" / "hook_frameworks.json";
  const std::string content = ReadAllText(p);

  // Original hardcoded core list.
  assert(content.find("enginefixes.dll") != std::string::npos);
  assert(content.find("crashlogger.dll") != std::string::npos);
  assert(content.find("crashloggersse.dll") != std::string::npos);
  assert(content.find("usvfs_x64.dll") != std::string::npos);
  assert(content.find("uvsfs64.dll") != std::string::npos);
  assert(content.find("sl.interposer.dll") != std::string::npos);
  assert(content.find("skse64.dll") != std::string::npos);
  assert(content.find("po3_tweaks.dll") != std::string::npos);
  assert(content.find("hdtsmp64.dll") != std::string::npos);

  // Added injection/framework examples.
  assert(content.find("d3d11.dll") != std::string::npos);
  assert(content.find("dxgi.dll") != std::string::npos);

  // Frameworks that act on other mods' INIs or scripts: a crash in them is
  // often fed by another mod, and turning them off breaks the mods that rely
  // on them (the SPID load crash of 2026-11-01 was told to disable it).
  assert(content.find("po3_spellperkitemdistributor.dll") != std::string::npos);
  assert(content.find("po3_keyworditemdistributor.dll") != std::string::npos);
  assert(content.find("skypatcher.dll") != std::string::npos);
  assert(content.find("po3_baseobjectswapper.dll") != std::string::npos);
  assert(content.find("po3_papyrusextender.dll") != std::string::npos);

  // Universal pass-through render/loop/condition/animation hook frameworks.
  assert(content.find("skyrimupscaler.dll") != std::string::npos);
  assert(content.find("communityshaders.dll") != std::string::npos);
  assert(content.find("openanimationreplacer.dll") != std::string::npos);
  assert(content.find("hitchhunter.dll") != std::string::npos);
  assert(content.find("lexiconskse.dll") != std::string::npos);
  assert(content.find("scrambledbugs.dll") != std::string::npos);
  assert(content.find("bugfixessse.dll") != std::string::npos);
  assert(content.find("jcontainers64.dll") != std::string::npos);
}

static void TestNoInternalWrapperForMinidumpFunctions()
{
  // After the dual-namespace unification, the internal:: wrappers that merely
  // forwarded to minidump:: should no longer exist in EvidenceBuilderInternalsUtil.cpp.
  // Callers now use minidump:: directly.
  const char* root = std::getenv("SKYDIAG_PROJECT_ROOT");
  assert(root && "SKYDIAG_PROJECT_ROOT must be set");

  const std::filesystem::path utilPath = std::filesystem::path(root) / "dump_tool" / "src" / "EvidenceBuilderUtil.cpp";
  const std::string utilContent = ReadSplitAwareText(utilPath);
  // Wrapper functions should be removed from the util file.
  assert(utilContent.find("bool IsKnownHookFramework") == std::string::npos);
  assert(utilContent.find("bool IsSystemishModule") == std::string::npos);
  assert(utilContent.find("bool IsLikelyWindowsSystemModulePath") == std::string::npos);
  assert(utilContent.find("bool IsGameExeModule") == std::string::npos);

  // Callers should use minidump:: directly.
  const std::filesystem::path callerPath = std::filesystem::path(root) / "dump_tool" / "src" / "EvidenceBuilder.cpp";
  const std::string callerContent = ReadAllText(callerPath);
  assert(callerContent.find("minidump::IsKnownHookFramework") != std::string::npos);
  assert(callerContent.find("minidump::IsSystemishModule") != std::string::npos);
  assert(callerContent.find("minidump::IsGameExeModule") != std::string::npos);
}

int main()
{
  TestJsonFileExists();
  TestKnownDllsPresent();
  TestNoInternalWrapperForMinidumpFunctions();
  return 0;
}
