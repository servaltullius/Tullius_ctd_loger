// ADR-0050: the 2026-12-23 crash in small. This program is SkyrimSE.exe with a
// console command table; a mod that hooked the console hands "coc" on, and the
// game's own code then calls a function of an object that something freed and
// reused. The production writer dumps it and the production analyzer reads it.

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Analyzer.h"
#include "HelperRuntimeTestUtils.h"
#include "SkyrimDiagHelper/DumpProfile.h"
#include "SkyrimDiagHelper/DumpWriter.h"

using skydiag::helper::CaptureKind;
using skydiag::helper::DumpMode;
using skydiag::helper::ResolveDumpProfile;
using skydiag::helper::WriteDumpWithStreams;
using skydiag::tests::runtime::MakeSharedLayout;
using skydiag::tests::runtime::MakeTempDir;
using skydiag::tests::runtime::OpenSelfProcessHandle;
using skydiag::tests::runtime::Require;

namespace {

volatile LONG g_work = 0;

struct WorldObject
{
  virtual ~WorldObject() = default;
  virtual int Attach(int cell) { return cell + g_work; }
};
WorldObject* volatile g_object = nullptr;

__declspec(noinline) int AttachToCell(int cell)
{
  const int attached = g_object->Attach(cell);
  InterlockedIncrement(&g_work);
  return attached;
}

// Addresses of another mod's code, left in the command's stack frame as an
// earlier call would leave them.
void* volatile g_leftover = nullptr;

__declspec(noinline) bool CenterOnCell()
{
  void* volatile leftovers[4] = { g_leftover, g_leftover, g_leftover, g_leftover };
  const int attached = AttachToCell(7);
  InterlockedIncrement(&g_work);
  return attached != 0 && leftovers[0] != &g_leftover;
}

bool QuitGame()
{
  InterlockedAdd(&g_work, 3);
  return true;
}

// The game's SCRIPT_FUNCTION: names, opcode, parameters, functions.
struct ScriptFunction
{
  const char* name;
  const char* alias;
  std::uint32_t opcode;
  std::uint32_t pad14;
  const char* help;
  std::uint8_t reference;
  std::uint8_t pad21;
  std::uint16_t parameterCount;
  std::uint32_t pad24;
  void* parameters;
  bool (*execute)();
  void* compile;
  void* condition;
  std::uint64_t flags;
};
static_assert(sizeof(ScriptFunction) == 0x50 && offsetof(ScriptFunction, execute) == 0x30);
ScriptFunction g_commands[] = {
  { "CenterOnCell", "COC", 0x11A, 0, "", 0, 0, 1, 0, nullptr, &CenterOnCell, nullptr, nullptr, 0 },
  { "QuitGame", "QQQ", 0x11B, 0, "", 0, 0, 0, 0, nullptr, &QuitGame, nullptr, nullptr, 0 },
};

// The console, called by the hooked console DLL through this signature.
__declspec(noinline) void RunConsoleCommand(int command, volatile LONG* done)
{
  g_commands[command].execute();
  InterlockedIncrement(done);
}

struct Crash
{
  DWORD tid = 0;
  EXCEPTION_RECORD record{};
  CONTEXT context{};
  std::filesystem::path dump;
  std::wstring error;
  bool written = false;
};

int WriteCrashDump(const EXCEPTION_POINTERS* pointers, Crash& crash)
{
  crash.tid = GetCurrentThreadId();
  crash.record = *pointers->ExceptionRecord;
  crash.context = *pointers->ContextRecord;
  // From another thread, so that the crashed one's stack holds still.
  std::thread writer([&crash] {
    auto shared = MakeSharedLayout();
    shared->header.crash_seq = 2;
    auto& out = shared->header.crash;
    out.exception_code = crash.record.ExceptionCode;
    out.faulting_tid = crash.tid;
    out.exception_addr = reinterpret_cast<std::uint64_t>(crash.record.ExceptionAddress);
    out.exception_record = crash.record;
    out.context = crash.context;
    const HANDLE process = OpenSelfProcessHandle();
    crash.written = WriteDumpWithStreams(process, GetCurrentProcessId(), crash.dump.wstring(), shared.get(),
      sizeof(skydiag::SharedLayout), {}, {}, /*isCrash=*/true,
      ResolveDumpProfile(DumpMode::kDefault, CaptureKind::Crash), /*isProcessSnapshot=*/false, &crash.error);
    CloseHandle(process);
  });
  writer.join();
  return EXCEPTION_EXECUTE_HANDLER;
}

using Console = void (*)(int command, volatile LONG* done);
using ConsoleHook = void (*)(Console console, int command, volatile LONG* done);

void RunThroughHook(ConsoleHook hook, Crash& crash)
{
  volatile LONG done = 0;
  __try {
    hook(&RunConsoleCommand, 0, &done);
  } __except (WriteCrashDump(GetExceptionInformation(), crash)) {
  }
}

bool Has(const std::wstring& text, std::wstring_view part)
{
  return text.find(part) != std::wstring::npos;
}

void TestCrashInsideAConsoleCommand(const std::filesystem::path& standIn)
{
  const auto folder = MakeTempDir(L"skydiag_console_command_crash_e2e");
  const auto modPath = folder / L"ConsoleHook.dll";
  std::filesystem::copy_file(standIn, modPath);
  const HMODULE mod = LoadLibraryW(modPath.c_str());
  Require(mod != nullptr, "The stand-in DLL must load");
  const auto hook = reinterpret_cast<ConsoleHook>(GetProcAddress(mod, "SkydiagFakePluginDraw"));
  Require(hook != nullptr, "The stand-in DLL must export its function");

  const auto otherPath = folder / L"OtherMod.dll";
  std::filesystem::copy_file(standIn, otherPath);
  const HMODULE other = LoadLibraryW(otherPath.c_str());
  Require(other != nullptr, "The second stand-in DLL must load");
  g_leftover = reinterpret_cast<void*>(GetProcAddress(other, "SkydiagFakePluginDraw"));

  // Where the object was there is other data now: what was its table's
  // address points at zeros on the heap.
  WorldObject object;
  auto* const zeros = static_cast<std::uint64_t*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  Require(zeros != nullptr, "VirtualAlloc failed");
  std::uint64_t table = 0;
  std::memcpy(&table, &object, sizeof(table));
  const auto address = reinterpret_cast<std::uint64_t>(zeros);
  std::memcpy(static_cast<void*>(&object), &address, sizeof(address));
  g_object = &object;
  Crash crash{};
  crash.dump = folder / L"SkyrimDiag_Crash_20261223_005328_342.dmp";
  RunThroughHook(hook, crash);
  std::memcpy(static_cast<void*>(&object), &table, sizeof(table));
  if (!crash.written) {
    std::fprintf(stderr, "dump failed: %ls\n", crash.error.c_str());
  }
  Require(crash.written, "The crash dump must be written");
  Require(crash.record.ExceptionAddress == nullptr, "The table's zeros send the call to 0");

  skydiag::dump_tool::AnalyzeOptions opt{};
  opt.language = skydiag::dump_tool::i18n::Language::kEnglish;
  opt.output_dir = folder.wstring();
  opt.use_crash_logger = false;
  skydiag::dump_tool::AnalysisResult r{};
  std::wstring err;
  Require(skydiag::dump_tool::AnalyzeDump(crash.dump.wstring(), folder.wstring(), opt, r, &err), "AnalyzeDump failed");

  for (const auto& frame : r.stackwalk_display_frames) {
    std::fprintf(stderr, "  %ls\n", frame.c_str());
  }
  std::fprintf(stderr, "command %s (%s), quick answer: %ls | %ls | %ls\n", r.console_command.name.c_str(),
    r.console_command.alias.c_str(), r.quick_answer.headline.c_str(), r.quick_answer.context_note.c_str(),
    r.quick_answer.how_it_crashed.c_str());
  Require(r.console_command.name == "CenterOnCell" && r.console_command.alias == "COC",
    "the command comes from the table in the program's file");
  Require(r.console_command_passers == std::vector<std::wstring>{ L"ConsoleHook.dll" }, "the mod it passed through");
  Require(r.fault_instruction.verdict == "null_jump" && !r.fault_instruction.object_table_register.empty() &&
            r.fault_instruction.object_table_address == address && Has(r.fault_instruction.call_site, L"SkyrimSE.exe+"),
    "the call through a table on the heap");
  Require(r.suspects.empty() && r.actionable_candidates.empty() && r.quick_answer.suspect_file.empty(),
    "neither the mod that hooked the console nor the one with addresses left on the stack is a suspect");
  Require(r.null_jump_scan_context.size() == 1u && r.null_jump_scan_context[0].module_filename == L"OtherMod.dll",
    "the stack scan did find the leftover addresses, and not the console hook's");
  Require(Has(r.quick_answer.context_note, L"the console command CenterOnCell (COC)") &&
            Has(r.quick_answer.how_it_crashed, L"already freed or overwritten"),
    "the quick answer tells both");

  VirtualFree(zeros, 0, MEM_RELEASE);
  FreeLibrary(other);
  FreeLibrary(mod);
  std::error_code ec;  // a scanner may still hold the new dump
  std::filesystem::remove_all(folder, ec);
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  try {
    Require(argc == 2, "Usage: SkyrimSE.exe <stand-in DLL>");
    TestCrashInsideAConsoleCommand(argv[1]);
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
