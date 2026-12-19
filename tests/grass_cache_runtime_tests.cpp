#include "HelperRuntimeTestUtils.h"
#include "HelperMainInternal.h"

#include <future>

using namespace skydiag::tests::runtime;
using namespace skydiag::helper::internal;
using namespace std::chrono_literals;

namespace {

// Use a real module snapshot of this test process. Only the name of the
// inert test DLL matters. No game folder, installed mods or saves are used.
void CheckTransitions(const std::filesystem::path& fixture)
{
  const auto dir = MakeTempDir(L"ngio");
  const auto marker = dir / L"PrecacheGrass.txt";
  auto shared = MakeSharedLayout();
  auto proc = MakeSelfAttachedProcess(shared.get());
  auto* flags = reinterpret_cast<volatile LONG*>(&shared->header.state_flags);
  auto wait = [&] { return WaitForGrassCacheExitInDirectory(proc, dir, dir); };
  auto start = [&] { return std::async(std::launch::async, wait); };
  auto load = [&](const wchar_t* filename) {
    const auto dll = dir / filename;
    std::filesystem::copy_file(fixture, dll);
    const auto handle = LoadLibraryW(dll.c_str());
    Require(handle != nullptr, "load test module");
    return handle;
  };
  Require(!wait(), "no marker: normal capture even before SKSE finishes");
  std::filesystem::create_directory(marker);
  Require(!wait(), "a directory is not a progress file");
  std::filesystem::remove(marker);
  WriteAllTextUtf8(marker, "partially generated cache");
  auto cfg = MakeTestConfig();
  cfg.suppressDuringGrassCaching = false;
  Require(!WaitForGrassCacheExit(cfg, proc, dir), "disabled option never waits");

  const HMODULE reader = load(L"GrassCacheHelperNG.dll");
  InterlockedExchange(flags, skydiag::kState_Loading);
  auto stale = start();
  Require(stale.wait_for(250ms) == std::future_status::timeout, "do not decide during SKSE load");
  InterlockedOr(flags, skydiag::kState_SksePluginsLoaded);
  Require(stale.wait_for(5s) == std::future_status::ready && !stale.get(), "a reader is not a generator");
  Require(ReadAllTextUtf8(marker) == "partially generated cache", "leave progress intact");
  FreeLibrary(reader);

  InterlockedExchange(flags, 0);
  Require(!wait(), "older plugin cleared its initial loading bit");
  InterlockedExchange(flags, skydiag::kState_Loading | skydiag::kState_Frozen);
  Require(!wait(), "a startup crash must not wait for PostLoad when no generator is loaded");
  InterlockedExchange(flags, skydiag::kState_Loading | skydiag::kState_ListenerRejected);
  Require(!wait(), "a live SKSE task queue can replace a missing listener");
  auto inaccessible = proc;
  inaccessible.pid = 0;
  InterlockedExchange(flags, skydiag::kState_SksePluginsLoaded);
  auto unknown = std::async(std::launch::async, [&] { return WaitForGrassCacheExitInDirectory(inaccessible, dir, dir); });
  Require(unknown.wait_for(300ms) == std::future_status::timeout, "an unreadable module list is not an empty one");
  InterlockedOr(flags, skydiag::kState_PlayRequested);
  Require(!unknown.get(), "resume on play even when the module list is unavailable");

  InterlockedExchange(flags, skydiag::kState_Loading);
  auto late = start();
  Require(late.wait_for(250ms) == std::future_status::timeout, "wait for a late generator");
  const HMODULE generator = load(L"ngio-NG.dll");
  InterlockedOr(flags, skydiag::kState_SksePluginsLoaded);
  Require(late.wait_for(450ms) == std::future_status::timeout, "suppress through main menu with NGIO");
  InterlockedOr(flags, skydiag::kState_Frozen);
  Require(late.wait_for(250ms) == std::future_status::timeout, "suppress a fault during generation");
  InterlockedOr(flags, skydiag::kState_PlayRequested);
  Require(late.wait_for(5s) == std::future_status::ready && !late.get(), "resume on save load or new game");
  Require(!wait(), "reattaching during play must not suppress capture again");

  // The generator removes its progress file immediately before terminating.
  // A signalled wait handle simulates that exit without ending this process.
  auto ending = proc;
  ending.process = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  Require(ending.process != nullptr, "create exit event");
  InterlockedExchange(flags, skydiag::kState_SksePluginsLoaded);
  auto finish = std::async(std::launch::async, [&] { return WaitForGrassCacheExitInDirectory(ending, dir, dir); });
  Require(finish.wait_for(400ms) == std::future_status::timeout, "wait during cache generation");
  std::filesystem::remove(marker);
  Require(finish.wait_for(300ms) == std::future_status::timeout, "no capture on marker removal alone");
  SetEvent(ending.process);
  Require(finish.get(), "generator exit must bypass the normal exit analysis");
  FreeLibrary(generator);
  WriteAllTextUtf8(marker, "");
  ending.pid = 0;  // No module snapshot after the process has exited.
  InterlockedExchange(flags, skydiag::kState_Loading | skydiag::kState_Frozen);
  Require(!WaitForGrassCacheExitInDirectory(ending, dir, dir),
    "a startup crash that already exited must reach exit drain");
  InterlockedExchange(flags, skydiag::kState_Loading);
  Require(WaitForGrassCacheExitInDirectory(ending, dir, dir), "a clean exit still stays quiet");
  CloseHandle(ending.process);

  WriteAllTextUtf8(marker, "");
  WriteAllTextUtf8(dir / L"Data/NetScriptFramework/Plugins/GrassControl.dll", "");
  auto legacy = start();
  Require(legacy.wait_for(300ms) == std::future_status::timeout, "protect managed SE generator");
  InterlockedOr(flags, skydiag::kState_PlayRequested);
  Require(!legacy.get(), "legacy generator must also resume on play");
  CloseAttachedProcess(&proc);
  std::filesystem::remove_all(dir);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  Require(argc == 2, "expected test DLL path");
  CheckTransitions(argv[1]);
}
