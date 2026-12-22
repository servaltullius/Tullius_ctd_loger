// What the frozen main thread was doing, with frame lists shaped like the
// user's real freeze dumps (2026-09-18 .. 09-28): four sleep-waits inside the
// engine's render pass and one wait inside the NVIDIA driver.

#include <cassert>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "MainThreadWait.h"

using skydiag::dump_tool::ClassifyMainThreadWait;
using skydiag::dump_tool::IsBystanderWait;
using skydiag::dump_tool::ModalStackFrame;

namespace {

ModalStackFrame System(std::wstring module, std::wstring symbol, std::uint64_t displacement = 0x14)
{
  ModalStackFrame frame{};
  frame.has_module = true;
  frame.module_filename = std::move(module);
  frame.symbol = std::move(symbol);
  frame.displacement = displacement;
  frame.is_system = true;
  return frame;
}

ModalStackFrame Plugin(std::wstring module, std::wstring modName = L"")
{
  ModalStackFrame frame{};
  frame.has_module = true;
  frame.module_filename = std::move(module);
  frame.inferred_mod_name = std::move(modName);
  return frame;
}

ModalStackFrame GameExe()
{
  auto frame = Plugin(L"SkyrimSE.exe");
  frame.is_game_exe = true;
  return frame;
}

ModalStackFrame Skse()
{
  auto frame = Plugin(L"skse64_1_6_1170.dll");
  frame.is_skse_runtime = true;
  return frame;
}

void TestEngineSleepWaitInRenderPass()
{
  const std::vector<ModalStackFrame> frames = {
    System(L"ntdll.dll", L"NtDelayExecution"),
    System(L"ntdll.dll", L"RtlDelayExecution", 0x34),
    System(L"KERNELBASE.dll", L"SleepEx", 0x91),
    GameExe(),
    GameExe(),
    Plugin(L"EngineFixes.dll", L"Engine Fixes"),
    GameExe(),
    Plugin(L"CommunityShaders.dll"),
    GameExe(),
    Plugin(L"CommunityShaders.dll"),
    Skse(),
    Plugin(L"hdtsmp64.dll", L"FSMP"),
    GameExe(),
    System(L"kernel32.dll", L"BaseThreadInitThunk", 0x17),
  };
  const auto wait = ClassifyMainThreadWait(frames);
  assert(wait.kind == "engine_wait");
  assert(wait.wait_class == "sleep");
  assert(wait.wait_api == L"KERNELBASE.dll!SleepEx");
  assert(wait.waiting_module == L"SkyrimSE.exe");
  // Plugins further down, once each, without the SKSE runtime.
  assert((wait.path_modules == std::vector<std::wstring>{ L"EngineFixes.dll", L"CommunityShaders.dll", L"hdtsmp64.dll" }));
  assert(IsBystanderWait(wait));
}

void TestGraphicsDriverWaitWithShortStack()
{
  // The walk stopped inside the driver: no caller is known.
  auto driver = Plugin(L"nvwgf2umx.dll");
  driver.is_system = true;  // DriverStore paths can look system-like
  const auto wait = ClassifyMainThreadWait({
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
    driver,
  });
  assert(wait.kind == "graphics_driver_wait");
  assert(wait.wait_class == "sync");
  assert(wait.waiting_module == L"nvwgf2umx.dll");
  assert(IsBystanderWait(wait));

  // A driver that is not marked system is still the graphics stack.
  const auto amd = ClassifyMainThreadWait({
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    Plugin(L"AMDXX64.DLL"),
    GameExe(),
  });
  assert(amd.kind == "graphics_driver_wait");
}

void TestPluginWaitAndRunning()
{
  const auto pluginWait = ClassifyMainThreadWait({
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
    Plugin(L"SomeMod.dll", L"Some Mod"),
    GameExe(),
  });
  assert(pluginWait.kind == "plugin_wait");
  assert(pluginWait.waiting_module == L"SomeMod.dll");
  assert(pluginWait.waiting_mod_name == L"Some Mod");
  assert(!IsBystanderWait(pluginWait));

  const auto running = ClassifyMainThreadWait({ Plugin(L"BusyMod.dll"), GameExe() });
  assert(running.kind == "running");
  assert(running.waiting_module == L"BusyMod.dll");
  assert(!IsBystanderWait(running));

  // Inside a CRT copy called by a plugin: still running, not waiting.
  const auto inCrt = ClassifyMainThreadWait({ System(L"VCRUNTIME140.dll", L"memcpy", 0x120), Plugin(L"BusyMod.dll") });
  assert(inCrt.kind == "running");
  assert(inCrt.waiting_module == L"BusyMod.dll");
}

// The 2026-12-22 freezes: driver calls from one place were caught once in a
// wait and twice running, and only the wait pointed at the driver. The running captures named
// the outermost plugin on the call path instead.
void TestRunningInsideTheGraphicsDriver()
{
  auto communityShaders = Plugin(L"CommunityShaders.dll", L"Community Shaders");
  communityShaders.is_hook_framework = true;
  const auto wait = ClassifyMainThreadWait({
    System(L"win32u.dll", L"NtGdiDdDDIGetDeviceState", 0x14),
    System(L"d3d11.dll", L""),
    Plugin(L"nvwgf2umx.dll"),
    Plugin(L"nvwgf2umx.dll"),
    System(L"d3d11.dll", L""),
    communityShaders,
    GameExe(),
    Plugin(L"EngineFixes.dll", L"Engine Fixes"),
    GameExe(),
    Plugin(L"BerserkerFrenzyInput.dll", L"BerserkerFrenzy"),
    GameExe(),
  });
  assert(wait.kind == "graphics_driver_running");
  assert(wait.waiting_module == L"nvwgf2umx.dll");
  assert(wait.waiting_mod_name.empty());
  assert(wait.wait_api.empty() && wait.wait_class.empty());
  assert((wait.path_modules ==
    std::vector<std::wstring>{ L"CommunityShaders.dll", L"EngineFixes.dll", L"BerserkerFrenzyInput.dll" }));
  assert(IsBystanderWait(wait));
  assert(skydiag::dump_tool::IsInGraphicsDriver(wait));
  assert(!skydiag::dump_tool::IsGpuWait(wait));
}

// For every top (driver, DirectX runtime, both, a Windows call above them) and
// every caller: the plugin that made the graphics call itself can be the one
// that never stops calling, so it stays a lead. The game, a hook framework, a
// DirectX proxy or a stack that ends in the driver does not make the plugins
// further down a lead.
void TestWhoCalledTheGraphicsDriverDecides()
{
  auto framework = Plugin(L"CommunityShaders.dll");
  framework.is_hook_framework = true;
  const auto enb = Plugin(L"d3d11.dll", L"ENB Series");
  const auto mod = Plugin(L"BusyMod.dll", L"Busy Mod");
  const auto deep = Plugin(L"DeepMod.dll", L"Deep Mod");
  const ModalStackFrame unreadable{};  // the walk left the known modules

  const std::vector<std::vector<ModalStackFrame>> tops = {
    { Plugin(L"nvwgf2umx.dll") },
    { System(L"d3d11.dll", L"") },
    { Plugin(L"amdxx64.dll"), System(L"d3d11.dll", L"") },
    { System(L"win32u.dll", L"NtGdiDdDDIGetDeviceState", 0x14), System(L"dxgi.dll", L""), Plugin(L"nvwgf2umx.dll") },
  };
  struct Caller
  {
    std::vector<ModalStackFrame> frames;
    bool plugin_made_the_call;
  };
  const std::vector<Caller> callers = {
    { {}, false },
    { { GameExe() }, false },
    { { Skse(), GameExe() }, false },
    { { framework, GameExe() }, false },
    { { enb, GameExe() }, false },
    { { enb, framework, GameExe() }, false },
    { { enb, unreadable }, false },
    { { unreadable }, false },
    { { mod, GameExe() }, true },
    { { enb, mod, GameExe() }, true },
    { { System(L"VCRUNTIME140.dll", L"memcpy", 0x20), mod, GameExe() }, true },
  };
  for (const auto& top : tops) {
    for (const auto& caller : callers) {
      auto frames = top;
      frames.insert(frames.end(), caller.frames.begin(), caller.frames.end());
      if (!caller.frames.empty()) {
        frames.push_back(deep);
        frames.push_back(GameExe());
      }
      const auto wait = ClassifyMainThreadWait(frames);
      assert(wait.kind == (caller.plugin_made_the_call ? "running" : "graphics_driver_running"));
      assert(IsBystanderWait(wait) == !caller.plugin_made_the_call);
      assert(skydiag::dump_tool::IsGraphicsStackModule(wait.waiting_module));

      // The same stack with a wait on top keeps its answer: the driver waits.
      auto waiting = frames;
      waiting.insert(waiting.begin(), System(L"ntdll.dll", L"NtWaitForSingleObject"));
      assert(ClassifyMainThreadWait(waiting).kind == "graphics_driver_wait");
    }
  }

  // A proxy running its own code is that mod running, as before.
  const auto proxy = ClassifyMainThreadWait({ enb, GameExe() });
  assert(proxy.kind == "running" && proxy.waiting_mod_name == L"ENB Series");
  assert(!IsBystanderWait(proxy));
}

void TestUnknownWhenTheTopCannotBeRead()
{
  // An unnamed system frame on top: no basis to call it waiting or running.
  auto unnamed = System(L"ntdll.dll", L"");
  assert(ClassifyMainThreadWait({ unnamed, Plugin(L"SomeMod.dll") }).kind == "unknown");
  // A wait whose caller the walk never reached.
  ModalStackFrame lost{};
  assert(ClassifyMainThreadWait({ System(L"ntdll.dll", L"NtDelayExecution"), lost }).kind == "unknown");
  // A far-off export name is not a wait API.
  assert(ClassifyMainThreadWait({ System(L"ntdll.dll", L"NtDelayExecution", 0x9000), Plugin(L"X.dll") }).kind == "unknown");
  assert(ClassifyMainThreadWait({}).kind.empty());
}

// The 0x60 code bytes ending at SkyrimSE.exe+0xe46e21 in the user's freeze
// dumps (game 1.6.1170): End(query) via vtable +0xE0, then a loop of
// GetData via vtable +0xE8, test, and Sleep(1) through the import table.
const std::vector<std::uint8_t> kFieldQueryPoll = {
  0x83, 0xfb, 0x03, 0x41, 0x0f, 0x43, 0xdc, 0x46, 0x38, 0xa4, 0x2b, 0x78, 0x6a, 0x28, 0x03, 0x75,
  0x69, 0x4c, 0x89, 0x74, 0x24, 0x70, 0x4d, 0x8b, 0xb4, 0xdd, 0x60, 0x6a, 0x28, 0x03, 0x44, 0x89,
  0x64, 0x24, 0x78, 0xc7, 0x44, 0x24, 0x20, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x0d, 0xbd, 0x19,
  0x44, 0x02, 0x4c, 0x8d, 0x44, 0x24, 0x78, 0x41, 0xb9, 0x04, 0x00, 0x00, 0x00, 0x49, 0x8b, 0xd6,
  0x48, 0x8b, 0x01, 0xff, 0x90, 0xe8, 0x00, 0x00, 0x00, 0x85, 0xc0, 0x78, 0x08, 0x8b, 0x44, 0x24,
  0x78, 0x85, 0xc0, 0x75, 0x12, 0xb9, 0x01, 0x00, 0x00, 0x00, 0xff, 0x15, 0x9f, 0x86, 0x90, 0x00,
};

void TestGpuQueryPollPattern()
{
  using skydiag::dump_tool::LooksLikeGpuQueryPoll;
  assert(LooksLikeGpuQueryPoll(kFieldQueryPoll));

  auto otherSlot = kFieldQueryPoll;  // vtable +0xE0 (End) is not GetData
  otherSlot[69] = 0xe0;
  assert(!LooksLikeGpuQueryPoll(otherSlot));

  auto notACall = kFieldQueryPoll;  // the return address does not follow a call
  notACall[90] = 0x90;
  assert(!LooksLikeGpuQueryPoll(notACall));

  // call rel32 instead of the import-table call also counts.
  auto rel32 = kFieldQueryPoll;
  rel32[90] = 0x90;
  rel32[91] = 0xe8;
  assert(LooksLikeGpuQueryPoll(rel32));

  // A vtable +0xE8 call whose result is not checked is some other object.
  auto unchecked = kFieldQueryPoll;
  unchecked[73] = 0x90;  // test eax,eax -> nop nop
  unchecked[74] = 0x90;
  assert(!LooksLikeGpuQueryPoll(unchecked));

  // cmp eax,1 (S_FALSE) also checks it.
  std::vector<std::uint8_t> cmpS_False(kFieldQueryPoll.begin(), kFieldQueryPoll.begin() + 73);
  cmpS_False.insert(cmpS_False.end(), { 0x83, 0xf8, 0x01, 0x74, 0x02 });
  cmpS_False.insert(cmpS_False.end(), { 0xb9, 0x01, 0x00, 0x00, 0x00, 0xff, 0x15, 0x9f, 0x86, 0x90, 0x00 });
  assert(LooksLikeGpuQueryPoll(cmpS_False));

  assert(!LooksLikeGpuQueryPoll({}));
  assert(!LooksLikeGpuQueryPoll({ 0xff, 0x15, 0x00, 0x00, 0x00, 0x00 }));
}

void TestEngineWaitNamesTheGpuQueryPoll()
{
  auto caller = GameExe();
  caller.code_before = kFieldQueryPoll;
  const std::vector<ModalStackFrame> frames = {
    System(L"ntdll.dll", L"NtDelayExecution"),
    System(L"KERNELBASE.dll", L"SleepEx", 0x91),
    caller,
    Plugin(L"EngineFixes.dll"),
  };
  const auto wait = ClassifyMainThreadWait(frames);
  assert(wait.kind == "engine_wait");
  assert(wait.engine_wait_detail == "gpu_query_poll");
  assert(skydiag::dump_tool::IsGpuWait(wait));

  // Without the code bytes (dump lacks them) it stays a plain engine wait.
  auto plain = frames;
  plain[2].code_before.clear();
  const auto unknownCode = ClassifyMainThreadWait(plain);
  assert(unknownCode.kind == "engine_wait" && unknownCode.engine_wait_detail.empty());
  assert(!skydiag::dump_tool::IsGpuWait(unknownCode));

  // A sync wait from the same code is not the Sleep poll.
  auto sync = frames;
  sync[0] = System(L"ntdll.dll", L"NtWaitForSingleObject");
  sync[1] = System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf);
  assert(ClassifyMainThreadWait(sync).engine_wait_detail.empty());
}

// The main thread waiting for game threads, as in the 2026-10-12 crash test
// (tools/crash_tester): the window/render thread sits in the engine's
// WaitForSingleObjectEx while a BSJobs job thread runs SKSE tasks.
skydiag::dump_tool::MainThreadWaitInfo EngineSyncWait()
{
  const std::vector<ModalStackFrame> frames = {
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
    GameExe(),
    GameExe(),
    Plugin(L"hdtsmp64.dll", L"FSMP"),
    GameExe(),
  };
  return ClassifyMainThreadWait(frames);
}

skydiag::dump_tool::ThreadTopFrames Thread(std::uint32_t tid, std::vector<ModalStackFrame> frames)
{
  return skydiag::dump_tool::ThreadTopFrames{ tid, std::move(frames) };
}

// Hitch Hunter's hooked game thread waiting for work: thread start, the
// game's thread function, the plugin, a sync wait. Present in every capture.
skydiag::dump_tool::ThreadTopFrames IdleHookedThread(std::uint32_t tid)
{
  return Thread(tid, {
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
    Plugin(L"HitchHunter.dll", L"Hitch Hunter And Fixes"),
    GameExe(),
    GameExe(),
    System(L"kernel32.dll", L"BaseThreadInitThunk", 0x17),
    System(L"ntdll.dll", L"RtlUserThreadStart", 0x2c),
  });
}

void TestBlockedGameThreadIsFound()
{
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::HasBlockedGameThread;

  auto wait = EngineSyncWait();
  assert(wait.kind == "engine_wait" && wait.wait_class == "sync");
  // Freeze 1: a job thread sleeping inside CrashTester.dll's SKSE task.
  FindBlockedGameThread(wait, {
    IdleHookedThread(9644),
    Thread(40400, {
      System(L"ntdll.dll", L"ZwDelayExecution"),
      System(L"ntdll.dll", L"RtlDelayExecution", 0x34),
      System(L"KERNELBASE.dll", L"SleepEx", 0x91),
      Plugin(L"CrashTester.dll", L"CrashTester (dev test)"),
      Plugin(L"CrashTester.dll", L"CrashTester (dev test)"),
      Skse(),
    }),
  });
  assert(HasBlockedGameThread(wait));
  assert(wait.blocked_thread_tid == 40400u && wait.blocked_module == L"CrashTester.dll");
  assert(wait.blocked_mod_name == L"CrashTester (dev test)" && wait.blocked_state == "waiting_in_plugin");
  assert(wait.blocked_top == L"KERNELBASE.dll!SleepEx" && wait.blocked_thread_count == 1u);

  // The same freeze re-analyzed after Hitch Hunter and CrashTester were
  // rebuilt (2026-10-14): both walks stop at the plugin frame. Hitch Hunter's
  // sync wait can no longer be shown to be its idle loop, and its shallower
  // plugin frame used to win the tie. It must not be the lead.
  auto rebuilt = EngineSyncWait();
  FindBlockedGameThread(rebuilt, {
    Thread(9644, {
      System(L"ntdll.dll", L"NtWaitForSingleObject"),
      System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
      Plugin(L"HitchHunter.dll", L"Hitch Hunter And Fixes"),
    }),
    Thread(40400, {
      System(L"ntdll.dll", L"ZwDelayExecution"),
      System(L"ntdll.dll", L"RtlDelayExecution", 0x34),
      System(L"KERNELBASE.dll", L"SleepEx", 0x91),
      Plugin(L"CrashTester.dll", L"CrashTester (dev test)"),
    }),
  });
  assert(rebuilt.blocked_thread_tid == 40400u && rebuilt.blocked_module == L"CrashTester.dll");
  assert(rebuilt.blocked_thread_count == 1u);

  // Freeze 2: engine code the plugin called, spinning on a lock.
  auto spin = EngineSyncWait();
  FindBlockedGameThread(spin, {
    IdleHookedThread(37948),
    Thread(9532, { GameExe(), GameExe(), GameExe(), GameExe(), Plugin(L"CrashTester.dll"), Skse() }),
  });
  assert(spin.blocked_thread_tid == 9532u && spin.blocked_state == "engine_call_from_plugin");
  assert(spin.blocked_top == L"SkyrimSE.exe");

  // Waiting inside a plugin outranks a plugin merely running; a shallower
  // plugin frame wins a tie.
  auto ranked = EngineSyncWait();
  FindBlockedGameThread(ranked, {
    Thread(1, { Plugin(L"Busy.dll"), GameExe() }),
    Thread(2, { System(L"KERNELBASE.dll", L"SleepEx"), GameExe(), Plugin(L"Deep.dll") }),
    Thread(3, { System(L"KERNELBASE.dll", L"SleepEx"), Plugin(L"Shallow.dll") }),
  });
  assert(ranked.blocked_module == L"Shallow.dll" && ranked.blocked_thread_count == 3u);

  // Crash test 2026-10-13 (F10): a plugin spinning reads the clock in a loop;
  // a named non-wait call above it is the plugin running, not waiting.
  auto busy = EngineSyncWait();
  FindBlockedGameThread(busy, {
    Thread(28596, {
      System(L"msvcp140.dll", L"Query_perf_counter"),
      Plugin(L"CrashTester.dll", L"CrashTester (dev test)"),
      Skse(),
    }),
  });
  assert(busy.blocked_module == L"CrashTester.dll" && busy.blocked_state == "running_in_plugin");
  assert(busy.blocked_top == L"msvcp140.dll!Query_perf_counter");
  // An unnamed system frame may be a wait, so it is not called running.
  auto unnamed = EngineSyncWait();
  FindBlockedGameThread(unnamed, {
    Thread(7, { System(L"ntdll.dll", L""), Plugin(L"CrashTester.dll") }),
  });
  assert(unnamed.blocked_state == "waiting_in_plugin");
  // Neither is a system call outside the wait lists: blocking I/O waits.
  auto blockingRead = EngineSyncWait();
  FindBlockedGameThread(blockingRead, {
    Thread(8, { System(L"ntdll.dll", L"NtReadFile"), System(L"KERNELBASE.dll", L"ReadFile"), Plugin(L"Pipe.dll") }),
  });
  assert(blockingRead.blocked_module == L"Pipe.dll" && blockingRead.blocked_state == "waiting_in_plugin");
  // SendMessage blocks until the main thread handles it: that thread waits in
  // its plugin and ranks above a plugin that only called into the engine.
  auto sendMessage = EngineSyncWait();
  FindBlockedGameThread(sendMessage, {
    Thread(9, { GameExe(), Plugin(L"Busy.dll") }),
    Thread(10, { System(L"win32u.dll", L"NtUserMessageCall"), System(L"user32.dll", L"SendMessageW"),
                 Plugin(L"Sender.dll"), Skse() }),
  });
  assert(sendMessage.blocked_module == L"Sender.dll" && sendMessage.blocked_state == "waiting_in_plugin");
}

// The 2026-10-22 freeze as the walk saw it: two game threads at the same
// engine instruction, five engine frames above SkyrimUpscaler.dll (which only
// called the engine's update) and ScrabsPapyrusExtender.dll.
skydiag::dump_tool::ThreadTopFrames EngineAboveUpscaler(std::uint32_t tid)
{
  auto upscaler = Plugin(L"SkyrimUpscaler.dll", L"houseCARL - SkyrimUpscalerAIOBuild22");
  return Thread(tid, {
    GameExe(), GameExe(), GameExe(), GameExe(), GameExe(),
    upscaler, Plugin(L"ScrabsPapyrusExtender.dll"), GameExe(), GameExe(), GameExe(), GameExe(), GameExe(),
  });
}

void TestDeepPluginIsOnlyTheCallPath()
{
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::HasBlockedGameThread;
  using skydiag::dump_tool::HasCallPathGameThread;
  using skydiag::dump_tool::kCallPathPluginDepth;

  auto deep = EngineSyncWait();
  FindBlockedGameThread(deep, { IdleHookedThread(43468), EngineAboveUpscaler(19588), EngineAboveUpscaler(12860) });
  assert(!HasBlockedGameThread(deep));
  assert(HasCallPathGameThread(deep));
  assert(deep.blocked_thread_tid == 19588u && deep.blocked_state == "engine_call_path");
  assert(deep.blocked_top == L"SkyrimSE.exe" && deep.blocked_thread_count == 2u);
  assert((deep.blocked_path_modules == std::vector<std::wstring>{ L"SkyrimUpscaler.dll", L"ScrabsPapyrusExtender.dll" }));

  // Plugin code at or near the top keeps the lead: four engine frames above
  // it (the crash tester's shape) is still engine code the plugin called.
  static_assert(kCallPathPluginDepth == 5u);
  auto nearTop = EngineSyncWait();
  FindBlockedGameThread(nearTop, {
    Thread(9532, { GameExe(), GameExe(), GameExe(), GameExe(), Plugin(L"CrashTester.dll"), Skse() }),
  });
  assert(HasBlockedGameThread(nearTop) && nearTop.blocked_state == "engine_call_from_plugin");
  assert(nearTop.blocked_path_modules.empty());
  auto top = EngineSyncWait();
  FindBlockedGameThread(top, { Thread(1, { Plugin(L"Busy.dll"), GameExe(), GameExe(), GameExe(), GameExe(), GameExe() }) });
  assert(HasBlockedGameThread(top) && top.blocked_state == "running_in_plugin");

  // Any thread with plugin code on top or waiting in it outranks one whose
  // plugin is only on the call path.
  auto ranked = EngineSyncWait();
  FindBlockedGameThread(ranked, {
    EngineAboveUpscaler(19588),
    Thread(7, { System(L"KERNELBASE.dll", L"SleepEx"), GameExe(), Plugin(L"Deep.dll") }),
  });
  assert(HasBlockedGameThread(ranked) && ranked.blocked_thread_tid == 7u && ranked.blocked_module == L"Deep.dll");
  assert(ranked.blocked_thread_count == 2u);

  // A plugin waiting under only system frames is not engine code at all.
  auto waiting = EngineSyncWait();
  FindBlockedGameThread(waiting, {
    Thread(8, { System(L"ntdll.dll", L"ZwDelayExecution"), System(L"ntdll.dll", L"RtlDelayExecution", 0x34),
                System(L"KERNELBASE.dll", L"SleepEx", 0x91), System(L"KERNELBASE.dll", L"SleepEx", 0x91),
                System(L"KERNELBASE.dll", L"SleepEx", 0x91), Plugin(L"Waiter.dll") }),
  });
  assert(HasBlockedGameThread(waiting) && waiting.blocked_state == "waiting_in_plugin");
}

void TestEngineSpinNanVerdict()
{
  using skydiag::dump_tool::ApplyEngineSpinNanVerdict;
  using skydiag::dump_tool::CallPathModules;
  using skydiag::dump_tool::EngineSpinInfo;
  using skydiag::dump_tool::EngineSpinLocation;
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::HasBlockedGameThread;
  using skydiag::dump_tool::HasCallPathGameThread;

  EngineSpinInfo spin{};
  spin.loop_found = true;
  spin.nan_detected = true;
  spin.tid = 9532;
  spin.rip_module = L"SkyrimSE.exe";
  spin.rip_offset = 0xd17465;
  spin.call_path_modules = { L"CrashTester.dll" };
  assert(EngineSpinLocation(spin) == L"SkyrimSE.exe+0xd17465");

  // The spinning thread was the lead: it stays, as call path only.
  auto same = EngineSyncWait();
  FindBlockedGameThread(same, {
    Thread(9532, { GameExe(), GameExe(), Plugin(L"CrashTester.dll"), Skse() }),
  });
  assert(HasBlockedGameThread(same));
  ApplyEngineSpinNanVerdict(same, spin);
  assert(!HasBlockedGameThread(same) && HasCallPathGameThread(same));
  assert((same.blocked_path_modules == std::vector<std::wstring>{ L"CrashTester.dll" }));

  // Another thread's lead is dropped: the engine loop names no plugin.
  auto other = EngineSyncWait();
  FindBlockedGameThread(other, { Thread(40, { Plugin(L"Busy.dll"), GameExe() }) });
  ApplyEngineSpinNanVerdict(other, spin);
  assert(!HasBlockedGameThread(other) && !HasCallPathGameThread(other) && other.blocked_thread_tid == 0u);

  // Without NaN nothing changes.
  auto plain = EngineSyncWait();
  FindBlockedGameThread(plain, { Thread(40, { Plugin(L"Busy.dll"), GameExe() }) });
  spin.nan_detected = false;
  ApplyEngineSpinNanVerdict(plain, spin);
  assert(HasBlockedGameThread(plain) && plain.blocked_module == L"Busy.dll");

  // Call path modules: no Windows, game, SKSE or graphics frames, once each.
  auto driver = Plugin(L"nvwgf2umx.dll");
  assert((CallPathModules({ System(L"ntdll.dll", L"NtWaitForSingleObject"), GameExe(), Plugin(L"A.dll"), Skse(), driver,
                            Plugin(L"a.DLL"), Plugin(L"B.dll") }) == std::vector<std::wstring>{ L"A.dll", L"B.dll" }));
}

void TestBlockedGameThreadIsNotInvented()
{
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::HasBlockedGameThread;

  // A plugin-owned idle loop alone is not a lead.
  auto idle = EngineSyncWait();
  FindBlockedGameThread(idle, { IdleHookedThread(9644) });
  assert(!HasBlockedGameThread(idle));
  // Nor one whose walk stops at the plugin with a sync wait on top: it cannot
  // be told apart from that idle loop.
  auto truncated = EngineSyncWait();
  FindBlockedGameThread(truncated, {
    Thread(9644, {
      System(L"ntdll.dll", L"NtWaitForSingleObject"),
      System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
      Plugin(L"HitchHunter.dll", L"Hitch Hunter And Fixes"),
      GameExe(),
    }),
  });
  assert(!HasBlockedGameThread(truncated));

  // The SKSE runtime, hook frameworks, the graphics stack and SkyrimDiag
  // itself are not plugin code here.
  auto framework = EngineSyncWait();
  auto hook = Plugin(L"EngineFixes.dll");
  hook.is_hook_framework = true;
  FindBlockedGameThread(framework, {
    Thread(1, { System(L"KERNELBASE.dll", L"SleepEx"), Skse(), GameExe() }),
    Thread(2, { System(L"KERNELBASE.dll", L"SleepEx"), hook, GameExe() }),
    Thread(3, { System(L"KERNELBASE.dll", L"SleepEx"), Plugin(L"nvwgf2umx.dll"), GameExe() }),
    Thread(4, { System(L"KERNELBASE.dll", L"SleepEx"), Plugin(L"SkyrimDiag.dll"), GameExe() }),
  });
  assert(!HasBlockedGameThread(framework));

  // Only when the main thread waits on a sync object in the engine: not for
  // the GPU poll (a Sleep) or a plugin's own wait.
  const ModalStackFrame sleepFrames[] = {
    System(L"ntdll.dll", L"NtDelayExecution"), System(L"KERNELBASE.dll", L"SleepEx"), GameExe(),
  };
  auto sleeping = ClassifyMainThreadWait({ std::begin(sleepFrames), std::end(sleepFrames) });
  const std::vector<skydiag::dump_tool::ThreadTopFrames> crashTester = {
    Thread(40400, { System(L"KERNELBASE.dll", L"SleepEx"), Plugin(L"CrashTester.dll") }),
  };
  FindBlockedGameThread(sleeping, crashTester);
  assert(!HasBlockedGameThread(sleeping));
  auto pluginWait = ClassifyMainThreadWait({
    System(L"ntdll.dll", L"NtWaitForSingleObject"), System(L"KERNELBASE.dll", L"WaitForSingleObjectEx"),
    Plugin(L"Other.dll"), GameExe() });
  assert(pluginWait.kind == "plugin_wait");
  FindBlockedGameThread(pluginWait, crashTester);
  assert(!HasBlockedGameThread(pluginWait));
}

}  // namespace

namespace {

// The 2026-10-18 freeze, synthetic: the main thread waits on a DXGI critical
// section owned by the DLSS frame-generation thread, which Crash Logger's
// thread dump (on another thread) suspended; the dump log stopped at 167 of
// 292 threads.
skydiag::dump_tool::MainThreadLockOwnerInfo SuspendedLockOwner()
{
  skydiag::dump_tool::MainThreadLockOwnerInfo owner{};
  owner.tid = 51944;
  owner.lock_type = "critical_section";
  owner.confirmed = true;
  owner.thread_name = L"nv.sl.dlss_g.thread.dlssg";
  owner.blocked_without_wait_object = true;
  owner.context_switches_stable = true;
  owner.ip_state = "not_after_syscall";
  return owner;
}

skydiag::dump_tool::CrashLoggerThreadDumpSignals TruncatedThreadDump()
{
  skydiag::dump_tool::CrashLoggerThreadDumpSignals signals{};
  signals.crash_logger_tid = 54776;
  signals.crash_logger_module = L"CrashLogger.dll";
  signals.is_thread_dump_log = true;
  signals.thread_dump_records = 167;
  signals.thread_dump_total_threads = 292;
  signals.thread_dump_has_current_thread = false;
  signals.log_before_dump = true;
  signals.freeze_started_after_thread_dump = true;
  signals.log_stopped_before_capture = true;
  return signals;
}

void TestCrashLoggerThreadDumpDeadlockFires()
{
  using skydiag::dump_tool::CrashLoggerThreadDumpDeadlockConfidence;
  using skydiag::dump_tool::EvaluateCrashLoggerThreadDumpDeadlock;
  using skydiag::dump_tool::i18n::ConfidenceLevel;

  const auto owner = SuspendedLockOwner();
  const auto deadlock = EvaluateCrashLoggerThreadDumpDeadlock(owner, TruncatedThreadDump());
  assert(deadlock.detected);
  assert(deadlock.crash_logger_tid == 54776u);
  assert(deadlock.thread_dump_truncated);
  assert(deadlock.thread_dump_records == 167u && deadlock.thread_dump_total_threads == 292u);
  assert(CrashLoggerThreadDumpDeadlockConfidence(owner, deadlock) == ConfidenceLevel::kHigh);

  // All records but no [CURRENT THREAD] still stopped early.
  auto noCurrent = TruncatedThreadDump();
  noCurrent.thread_dump_records = 292;
  assert(EvaluateCrashLoggerThreadDumpDeadlock(owner, noCurrent).detected);

  // One WCT pass: medium.
  auto onePass = owner;
  onePass.confirmed = false;
  assert(CrashLoggerThreadDumpDeadlockConfidence(onePass, EvaluateCrashLoggerThreadDumpDeadlock(onePass, TruncatedThreadDump())) ==
         ConfidenceLevel::kMedium);

  // Suspended inside a system call: the other signals carry it, at medium.
  auto inSyscall = SuspendedLockOwner();
  inSyscall.ip_state = "after_syscall";
  const auto syscallDeadlock = EvaluateCrashLoggerThreadDumpDeadlock(inSyscall, TruncatedThreadDump());
  assert(syscallDeadlock.detected);
  assert(CrashLoggerThreadDumpDeadlockConfidence(inSyscall, syscallDeadlock) == ConfidenceLevel::kMedium);
}

void TestCrashLoggerThreadDumpDeadlockNeedsEverySignal()
{
  using skydiag::dump_tool::EvaluateCrashLoggerThreadDumpDeadlock;

  // Its code could not be read: no claim.
  auto unreadable = SuspendedLockOwner();
  unreadable.ip_state.clear();
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(unreadable, TruncatedThreadDump()).detected);
  // The owner waits on something WCT can see.
  auto waiting = SuspendedLockOwner();
  waiting.blocked_without_wait_object = false;
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(waiting, TruncatedThreadDump()).detected);
  // No owner.
  auto noOwner = SuspendedLockOwner();
  noOwner.tid = 0;
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(noOwner, TruncatedThreadDump()).detected);

  // No Crash Logger frames on any other thread, or only on the owner itself.
  auto noCrashLogger = TruncatedThreadDump();
  noCrashLogger.crash_logger_tid = 0;
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(SuspendedLockOwner(), noCrashLogger).detected);
  auto ownerIsCrashLogger = TruncatedThreadDump();
  ownerIsCrashLogger.crash_logger_tid = 51944;
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(SuspendedLockOwner(), ownerIsCrashLogger).detected);

  // The thread dump finished (it resumed every thread), or there is no
  // thread dump log to show it stopped.
  auto complete = TruncatedThreadDump();
  complete.thread_dump_records = 292;
  complete.thread_dump_has_current_thread = true;
  const auto finished = EvaluateCrashLoggerThreadDumpDeadlock(SuspendedLockOwner(), complete);
  assert(!finished.detected && !finished.thread_dump_truncated);
  auto noLog = TruncatedThreadDump();
  noLog.is_thread_dump_log = false;
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(SuspendedLockOwner(), noLog).detected);

  // The game had frozen before the thread dump started: the player pressed
  // the hotkey because of the freeze, which the dump did not cause.
  auto alreadyFrozen = TruncatedThreadDump();
  alreadyFrozen.freeze_started_after_thread_dump = false;
  const auto pressedDuringFreeze = EvaluateCrashLoggerThreadDumpDeadlock(SuspendedLockOwner(), alreadyFrozen);
  assert(!pressedDuringFreeze.detected && !pressedDuringFreeze.freeze_started_after_thread_dump);
  // The log was still being written at capture time: not stopped.
  auto stillWriting = TruncatedThreadDump();
  stillWriting.log_stopped_before_capture = false;
  assert(!EvaluateCrashLoggerThreadDumpDeadlock(SuspendedLockOwner(), stillWriting).detected);
}

// FILETIME ticks per second.
constexpr std::uint64_t kSecond = 10'000'000ull;

void TestThreadDumpTiming()
{
  using skydiag::dump_tool::FreezeStartedAfterThreadDump;
  using skydiag::dump_tool::ThreadDumpLogStoppedBeforeCapture;

  // 2026-10-18: thread dump log 19:04:09, capture 19:04:44 with the
  // heartbeat 11.6 s old, so the game froze at about 19:04:32.
  const std::uint64_t logStart = 1000 * kSecond;
  const std::uint64_t capture = logStart + 35 * kSecond;
  assert(FreezeStartedAfterThreadDump(capture, 11.6, logStart));
  // Frozen 40 s before the capture, 5 s before the dump started: the hotkey
  // was pressed during an existing freeze.
  assert(!FreezeStartedAfterThreadDump(capture, 40.0, logStart));
  // Whole-second file names: up to the tolerance before the dump still counts.
  assert(FreezeStartedAfterThreadDump(capture, 36.5, logStart));
  assert(!FreezeStartedAfterThreadDump(capture, 37.5, logStart));
  // Unknown inputs never pass.
  assert(!FreezeStartedAfterThreadDump(0, 11.6, logStart));
  assert(!FreezeStartedAfterThreadDump(capture, 11.6, 0));
  assert(!FreezeStartedAfterThreadDump(capture, -1.0, logStart));

  assert(ThreadDumpLogStoppedBeforeCapture(logStart + 2 * kSecond, capture));
  assert(!ThreadDumpLogStoppedBeforeCapture(capture, capture));
  assert(!ThreadDumpLogStoppedBeforeCapture(capture + kSecond, capture));
  assert(!ThreadDumpLogStoppedBeforeCapture(0, capture));
  assert(!ThreadDumpLogStoppedBeforeCapture(logStart, 0));
}

// The deadlock verdict leaves no mod lead: the main thread's suspects go, and
// so does a game thread FindBlockedGameThread named (it would come back as a
// medium lead after the suspects were dropped).
void TestDeadlockVerdictDropsEveryStackLead()
{
  skydiag::dump_tool::AnalysisResult r{};
  skydiag::dump_tool::SuspectItem suspect{};
  suspect.module_filename = L"hdtsmp64.dll";
  r.suspects.push_back(suspect);
  r.main_thread_wait = EngineSyncWait();
  skydiag::dump_tool::FindBlockedGameThread(r.main_thread_wait, {
    Thread(40400, { System(L"KERNELBASE.dll", L"SleepEx"), Plugin(L"CrashTester.dll") }),
  });
  assert(skydiag::dump_tool::HasBlockedGameThread(r.main_thread_wait));
  skydiag::dump_tool::ApplyCrashLoggerThreadDumpDeadlockVerdict(r);
  assert(r.suspects.empty());
  assert(!skydiag::dump_tool::HasBlockedGameThread(r.main_thread_wait));
  assert(r.main_thread_wait.blocked_thread_tid == 0u && r.main_thread_wait.blocked_top.empty());
  assert(r.main_thread_wait.kind == "engine_wait");
}

// With a lock owner WCT named, the main thread waits for that thread: another
// game thread in plugin code is not the lead, the owner can be.
void TestBlockedGameThreadIsTheLockOwner()
{
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::HasBlockedGameThread;

  const std::vector<skydiag::dump_tool::ThreadTopFrames> threads = {
    Thread(40400, { System(L"KERNELBASE.dll", L"SleepEx"), Plugin(L"CrashTester.dll") }),
    Thread(51000, { GameExe(), Plugin(L"Owner.dll") }),
  };
  auto other = EngineSyncWait();
  FindBlockedGameThread(other, threads, /*lockOwnerTid=*/51944);
  assert(!HasBlockedGameThread(other));
  auto owner = EngineSyncWait();
  FindBlockedGameThread(owner, threads, /*lockOwnerTid=*/51000);
  assert(HasBlockedGameThread(owner) && owner.blocked_thread_tid == 51000u && owner.blocked_module == L"Owner.dll");
  auto none = EngineSyncWait();
  FindBlockedGameThread(none, threads);
  assert(none.blocked_thread_tid == 40400u);
}

void TestCodeBeforeShapes()
{
  using skydiag::dump_tool::EndsWithCallInstruction;
  using skydiag::dump_tool::EndsWithSyscall;

  // ntdll!NtWaitForAlertByThreadId: mov r10,rcx; mov eax,1E4h; ... syscall.
  assert(EndsWithSyscall({ 0x4C, 0x8B, 0xD1, 0x0F, 0x05 }));
  assert(!EndsWithSyscall({ 0x00, 0x00 }));
  assert(!EndsWithSyscall({ 0x05 }));

  assert(EndsWithCallInstruction({ 0x90, 0x90, 0xE8, 0x10, 0x20, 0x30, 0x40 }));        // call rel32
  assert(EndsWithCallInstruction({ 0x90, 0xFF, 0x15, 0x10, 0x20, 0x30, 0x40 }));        // call [rip+disp32]
  assert(EndsWithCallInstruction({ 0x90, 0x90, 0x90, 0x90, 0x90, 0xFF, 0xD0 }));        // call rax
  assert(EndsWithCallInstruction({ 0x90, 0x90, 0x90, 0x90, 0xFF, 0x50, 0x18 }));        // call [rax+18h]
  assert(!EndsWithCallInstruction({ 0x48, 0x8B, 0x05, 0x10, 0x20, 0x30, 0x40 }));       // mov rax,[rip+..]
  assert(!EndsWithCallInstruction({ 0xE8, 0x00, 0x00, 0x00 }));                          // too short
}

void TestLockOwnerFramesNameTheFirstNonWindowsModule()
{
  using skydiag::dump_tool::DescribeLockOwnerFrames;
  using skydiag::dump_tool::DescribeLockOwnerThread;

  auto owner = SuspendedLockOwner();
  auto driver = System(L"nvwgf2umx.dll", L"NVAPI_DirectMethods", 0x92b19);
  DescribeLockOwnerFrames(owner, {
    System(L"ntdll.dll", L"LdrGetDllHandle", 0x2da),
    System(L"KERNELBASE.dll", L"GetModuleHandleA", 0x9b),
    driver,
    Plugin(L"sl.dlss_g.dll"),
  });
  // The driver sits under Windows paths but still names the work.
  assert(owner.top_module == L"nvwgf2umx.dll");
  assert(owner.top_frames.size() == 4u);
  assert(owner.top_frames[0] == L"ntdll.dll!LdrGetDllHandle+0x2da");
  // A far export name says nothing about the function.
  assert(owner.top_frames[2] == L"nvwgf2umx.dll");
  assert(DescribeLockOwnerThread(owner, true) ==
         L"thread 51944 (nv.sl.dlss_g.thread.dlssg, top module: nvwgf2umx.dll)");
  owner.thread_name.clear();
  owner.top_module.clear();
  assert(DescribeLockOwnerThread(owner, false) == L"스레드 51944");
}

void TestGameFolderDirectXProxyIsNotGraphicsStack()
{
  using skydiag::dump_tool::DescribeLockOwnerFrames;
  using skydiag::dump_tool::IsBystanderWait;
  using skydiag::dump_tool::IsLockOwnerInGraphicsStack;

  // Game-folder ENB d3d11.dll (is_system == false) is a mod, not the Windows
  // DirectX runtime, so waiting inside it is a plugin_wait.
  auto enbD3d11 = Plugin(L"d3d11.dll", L"ENB Series");
  enbD3d11.module_path = L"G:\\Skyrim\\d3d11.dll";
  const auto enbWait = ClassifyMainThreadWait({
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
    enbD3d11,
    GameExe(),
  });
  assert(enbWait.kind == "plugin_wait");
  assert(enbWait.waiting_module == L"d3d11.dll");
  assert(enbWait.waiting_mod_name == L"ENB Series");
  assert(!IsBystanderWait(enbWait));

  // Windows System32 d3d11.dll (is_system == true) remains graphics_driver_wait.
  const auto sysWait = ClassifyMainThreadWait({
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"KERNELBASE.dll", L"WaitForSingleObjectEx", 0xaf),
    System(L"d3d11.dll", L"CContext::Flush", 0x20),
    GameExe(),
  });
  assert(sysWait.kind == "graphics_driver_wait");
  assert(sysWait.waiting_module == L"d3d11.dll");
  assert(IsBystanderWait(sysWait));

  // Lock owner in game-folder ReShade dxgi.dll is not treated as GPU driver.
  auto proxyOwner = SuspendedLockOwner();
  auto reshade = Plugin(L"dxgi.dll", L"ReShade");
  reshade.module_path = L"G:\\Skyrim\\dxgi.dll";
  DescribeLockOwnerFrames(proxyOwner, {
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    reshade,
  });
  assert(proxyOwner.top_module == L"dxgi.dll");
  assert(proxyOwner.top_module_path == L"G:\\Skyrim\\dxgi.dll");
  assert(!proxyOwner.top_module_is_system);
  assert(!IsLockOwnerInGraphicsStack(proxyOwner));

  // Lock owner in System32 dxgi.dll or nvwgf2umx.dll stays in graphics stack.
  auto sysOwner = SuspendedLockOwner();
  DescribeLockOwnerFrames(sysOwner, {
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    System(L"dxgi.dll", L"CDXGISwapChain::Present", 0x40),
  });
  assert(sysOwner.top_module == L"dxgi.dll");
  assert(sysOwner.top_module_is_system);
  assert(IsLockOwnerInGraphicsStack(sysOwner));

  auto driverOwner = SuspendedLockOwner();
  DescribeLockOwnerFrames(driverOwner, {
    System(L"ntdll.dll", L"NtWaitForSingleObject"),
    Plugin(L"nvwgf2umx.dll"),
  });
  assert(driverOwner.top_module == L"nvwgf2umx.dll");
  assert(IsLockOwnerInGraphicsStack(driverOwner));
}

void TestBlockedThreadTopDropsFarExportSymbol()
{
  using skydiag::dump_tool::FindBlockedGameThread;

  auto wait = EngineSyncWait();
  FindBlockedGameThread(wait, {
    Thread(61292u, {
      System(L"ucrtbase.dll", L"get_wpgmptr", 0x3000),
      Plugin(L"winmm.dll"),
      GameExe(),
    }),
  });
  assert(wait.blocked_thread_tid == 61292u);
  assert(wait.blocked_module == L"winmm.dll");
  assert(wait.blocked_top == L"ucrtbase.dll");
}

void TestActivelyRunningPluginThreadIsNotWaitingInPlugin()
{
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::IsBlockedGameThreadActivelyRunning;

  // A worker writing logs (ucrtbase!fwrite -> ntdll!NtWriteFile) with both it
  // and a pool peer actively Running is a running_in_plugin lead (rank 2).
  auto activeThread = Thread(54240u, {
    System(L"ntdll.dll", L"NtWriteFile", 0x14),
    System(L"ucrtbase.dll", L"fwrite", 0x40),
    Plugin(L"DtryKeyUtil.dll", L"PaulMix's dTry Key Utils extend"),
    GameExe(),
  });
  activeThread.wct_actively_running = true;
  activeThread.wct_pool_peer_running = true;

  auto wait = EngineSyncWait();
  FindBlockedGameThread(wait, { activeThread });
  assert(wait.blocked_thread_tid == 54240u);
  assert(wait.blocked_module == L"DtryKeyUtil.dll");
  assert(wait.blocked_state == "running_in_plugin");
  assert(wait.blocked_top == L"ucrtbase.dll!fwrite");
  assert(wait.blocked_thread_wct_running);
  assert(IsBlockedGameThreadActivelyRunning(wait));

  // When a genuinely blocked plugin thread is also present, it outranks the
  // actively running thread.
  auto blockedThread = Thread(40400u, {
    System(L"ntdll.dll", L"ZwDelayExecution", 0x14),
    System(L"KERNELBASE.dll", L"SleepEx", 0x80),
    Plugin(L"CrashTester.dll", L"CrashTester"),
    GameExe(),
  });
  auto wait2 = EngineSyncWait();
  FindBlockedGameThread(wait2, { activeThread, blockedThread });
  assert(wait2.blocked_thread_tid == 40400u);
  assert(wait2.blocked_module == L"CrashTester.dll");
  assert(wait2.blocked_state == "waiting_in_plugin");
  assert(!wait2.blocked_thread_wct_running);
  assert(!IsBlockedGameThreadActivelyRunning(wait2));

  // Even a non-running rank-2 thread (running_in_plugin without WCT Running)
  // must outrank a WCT-actively-running rank-1 thread (engine_call_from_plugin).
  auto activeRank1 = Thread(55001u, {
    GameExe(),
    Plugin(L"BusyCaller.dll", L"Busy Caller"),
    GameExe(),
  });
  activeRank1.wct_actively_running = true;
  activeRank1.wct_pool_peer_running = true;
  auto nonRunningRank2 = Thread(55002u, {
    Plugin(L"StuckPlugin.dll", L"Stuck Plugin"),
    GameExe(),
  });
  auto wait3 = EngineSyncWait();
  FindBlockedGameThread(wait3, { activeRank1, nonRunningRank2 });
  assert(wait3.blocked_thread_tid == 55002u);
  assert(wait3.blocked_module == L"StuckPlugin.dll");
  assert(!wait3.blocked_thread_wct_running);
  assert(!IsBlockedGameThreadActivelyRunning(wait3));

  // When WCT explicitly confirms the thread as the lock owner (lockOwnerTid != 0),
  // do not demote it as merely "actively running".
  auto waitOwner = EngineSyncWait();
  FindBlockedGameThread(waitOwner, { activeThread }, /*lockOwnerTid=*/54240u);
  assert(waitOwner.blocked_thread_tid == 54240u);
  assert(waitOwner.blocked_module == L"DtryKeyUtil.dll");
  assert(!waitOwner.blocked_thread_wct_running);
  assert(!IsBlockedGameThreadActivelyRunning(waitOwner));

  // Deadlock verdict helpers must clear blocked_thread_wct_running.
  auto deadlockWait = wait;
  assert(deadlockWait.blocked_thread_wct_running);
  skydiag::dump_tool::ApplyEngineLockDeadlockVerdict(deadlockWait);
  assert(!deadlockWait.blocked_thread_wct_running);
  assert(!IsBlockedGameThreadActivelyRunning(deadlockWait));

  // A WCT-running plugin worker (priority 2+3 = 5) at pluginIndex 6 must still
  // outrank an engine_call_path thread (priority 6) at pluginIndex 5.
  auto deepRunningWorker = Thread(55010u, {
    System(L"ntdll.dll", L"NtWriteFile", 0x14),
    System(L"ucrtbase.dll", L"fwrite", 0x40),
    System(L"ucrtbase.dll", L"fflush", 0x20),
    System(L"ucrtbase.dll", L"fflush", 0x20),
    System(L"ucrtbase.dll", L"fflush", 0x20),
    System(L"ucrtbase.dll", L"fflush", 0x20),
    Plugin(L"ActiveWorker.dll", L"Active Worker"),
    GameExe(),
  });
  deepRunningWorker.wct_actively_running = true;
  deepRunningWorker.wct_pool_peer_running = true;
  auto callPathThread = EngineAboveUpscaler(55011u);  // pluginIndex == 5
  auto wait4 = EngineSyncWait();
  FindBlockedGameThread(wait4, { callPathThread, deepRunningWorker });
  assert(wait4.blocked_thread_tid == 55010u);
  assert(wait4.blocked_module == L"ActiveWorker.dll");
  assert(wait4.blocked_state == "running_in_plugin");
  assert(wait4.blocked_thread_wct_running);
}

void TestWctRunningPluginDemotionRequiresPoolPeer()
{
  using skydiag::dump_tool::FindBlockedGameThread;
  using skydiag::dump_tool::IsBlockedGameThreadActivelyRunning;
  using skydiag::dump_tool::SetGameThreadWctActivity;

  constexpr std::uint32_t kWorkerTid = 54240u;
  constexpr std::uint32_t kSamePoolTid = 54241u;
  constexpr std::uint32_t kOtherPoolTid = 54242u;
  constexpr std::uint64_t kWorkerStart = 0x140010000u;
  constexpr std::uint64_t kOtherPoolStart = 0x140020000u;
  std::vector gameThreads{ Thread(kWorkerTid, {
    System(L"ntdll.dll", L"NtWriteFile", 0x14),
    System(L"ucrtbase.dll", L"fwrite", 0x40),
    Plugin(L"DtryKeyUtil.dll"),
    GameExe(),
  }) };
  const std::unordered_map<std::uint32_t, std::uint64_t> starts{
    { kWorkerTid, kWorkerStart }, { kSamePoolTid, kWorkerStart }, { kOtherPoolTid, kOtherPoolStart },
  };

  SetGameThreadWctActivity(gameThreads, starts, { kWorkerTid });
  assert(gameThreads.front().start_address == kWorkerStart);
  assert(gameThreads.front().wct_actively_running);
  assert(!gameThreads.front().wct_pool_peer_running);
  auto alone = EngineSyncWait();
  FindBlockedGameThread(alone, gameThreads);
  assert(alone.blocked_thread_tid == kWorkerTid);
  // WCT saw it running, so its state says so, but with no running pool peer
  // it is not demoted (the main thread may be waiting for exactly this job).
  assert(alone.blocked_state == "running_in_plugin");
  assert(!alone.blocked_thread_wct_running);
  assert(!IsBlockedGameThreadActivelyRunning(alone));

  // A pool peer can be observed by WCT without appearing in the side walk.
  SetGameThreadWctActivity(gameThreads, starts, { kWorkerTid, kSamePoolTid });
  assert(gameThreads.front().wct_pool_peer_running);
  auto withPeer = EngineSyncWait();
  FindBlockedGameThread(withPeer, gameThreads);
  assert(withPeer.blocked_thread_tid == kWorkerTid);
  assert(withPeer.blocked_state == "running_in_plugin");
  assert(withPeer.blocked_thread_wct_running);
  assert(IsBlockedGameThreadActivelyRunning(withPeer));

  auto lockOwner = EngineSyncWait();
  FindBlockedGameThread(lockOwner, gameThreads, kWorkerTid);
  assert(lockOwner.blocked_thread_tid == kWorkerTid);
  // A WCT lock owner is judged by its frames, as before the WCT rule.
  assert(lockOwner.blocked_state == "waiting_in_plugin");
  assert(!lockOwner.blocked_thread_wct_running);

  SetGameThreadWctActivity(gameThreads, starts, { kWorkerTid, kOtherPoolTid });
  assert(!gameThreads.front().wct_pool_peer_running);
  auto otherPool = EngineSyncWait();
  FindBlockedGameThread(otherPool, gameThreads);
  assert(otherPool.blocked_thread_tid == kWorkerTid);
  assert(otherPool.blocked_state == "running_in_plugin");
  assert(!otherPool.blocked_thread_wct_running);

  SetGameThreadWctActivity(gameThreads, { { kWorkerTid, 0u }, { kSamePoolTid, 0u } }, { kWorkerTid, kSamePoolTid });
  assert(gameThreads.front().start_address == 0u);
  assert(!gameThreads.front().wct_pool_peer_running);

  // Same rank and plugin depth: the thread WCT did not see running (stuck)
  // leads the sole running worker, in either input order.
  auto soleRunner = Thread(kWorkerTid, { Plugin(L"BusyPlugin.dll"), GameExe() });
  soleRunner.wct_actively_running = true;
  auto stuck = Thread(kSamePoolTid, { Plugin(L"StuckPlugin.dll"), GameExe() });
  auto tieA = EngineSyncWait();
  FindBlockedGameThread(tieA, { soleRunner, stuck });
  assert(tieA.blocked_thread_tid == kSamePoolTid);
  assert(!tieA.blocked_thread_wct_running);
  auto tieB = EngineSyncWait();
  FindBlockedGameThread(tieB, { stuck, soleRunner });
  assert(tieB.blocked_thread_tid == kSamePoolTid);
}

}  // namespace

int main()
{
  TestEngineSleepWaitInRenderPass();
  TestGraphicsDriverWaitWithShortStack();
  TestPluginWaitAndRunning();
  TestRunningInsideTheGraphicsDriver();
  TestWhoCalledTheGraphicsDriverDecides();
  TestUnknownWhenTheTopCannotBeRead();
  TestGpuQueryPollPattern();
  TestEngineWaitNamesTheGpuQueryPoll();
  TestBlockedGameThreadIsFound();
  TestBlockedGameThreadIsNotInvented();
  TestDeepPluginIsOnlyTheCallPath();
  TestEngineSpinNanVerdict();
  TestCrashLoggerThreadDumpDeadlockFires();
  TestCrashLoggerThreadDumpDeadlockNeedsEverySignal();
  TestThreadDumpTiming();
  TestDeadlockVerdictDropsEveryStackLead();
  TestBlockedGameThreadIsTheLockOwner();
  TestCodeBeforeShapes();
  TestLockOwnerFramesNameTheFirstNonWindowsModule();
  TestGameFolderDirectXProxyIsNotGraphicsStack();
  TestBlockedThreadTopDropsFarExportSymbol();
  TestWctRunningPluginDemotionRequiresPoolPeer();
  TestActivelyRunningPluginThreadIsNotWaitingInPlugin();
  return 0;
}
