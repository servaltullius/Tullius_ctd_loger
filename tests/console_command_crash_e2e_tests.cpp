// ADR-0050: crashes inside console commands in small. This program is
// SkyrimSE.exe with a console command table. 2026-12-23: a mod that hooked the
// console hands "coc" on, and the game's own code then calls a function of an
// object that something freed and reused. 2026-12-27: the command is another
// mod's ("smp reset" of hdtsmp64.dll), which only the running game knows. The
// production writer dumps them and the production analyzer reads them.

#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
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

// Two commands of the game's table have this function, so it names neither.
const volatile LONG* volatile g_missing = nullptr;
__declspec(noinline) LONG ReadGraph(int field)
{
  return g_missing[field] + 5;
}

__declspec(noinline) void DrawGraph(int field, volatile LONG* state)
{
  InterlockedAdd(state, ReadGraph(field));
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
  { "LTGraph", "", 0x11C, 0, "", 0, 0, 0, 0, nullptr, reinterpret_cast<bool (*)()>(&DrawGraph), nullptr, nullptr, 0 },
  { "RTGraph", "", 0x11D, 0, "", 0, 0, 0, 0, nullptr, reinterpret_cast<bool (*)()>(&DrawGraph), nullptr, nullptr, 0 },
};

// The console, called by the hooked console DLL through this signature.
__declspec(noinline) void RunConsoleCommand(int command, volatile LONG* done)
{
  g_commands[command].execute();
  InterlockedIncrement(done);
}

// The function of the game that runs a line of a console script
// (console_command_line_x64.asm): calls execute(a, b, c).
extern "C" void SkydiagRunCommandLine(void* execute, void* a, void* b, void* c);

// What the line's command is: a function and what it is called with.
struct CommandLine
{
  void* execute = nullptr;
  void* a = nullptr;
  void* b = nullptr;
  void* c = nullptr;
};
CommandLine g_line;

__declspec(noinline) void RunConsoleLine(int, volatile LONG* done)
{
  SkydiagRunCommandLine(g_line.execute, g_line.a, g_line.b, g_line.c);
  InterlockedIncrement(done);
}

// A function of the game that its table does not have.
__declspec(noinline) void UnlistedCommand(int field, volatile LONG* state)
{
  InterlockedAdd(state, g_missing[field]);
}

// Address Library format 5 (Skyrim 1.7): offsets by ID, here only the one of
// the function that runs a console line. It lies next to this program while the
// tests run.
constexpr std::uint32_t kCommandLineId = 23329;

class AddressLibraryFile
{
public:
  AddressLibraryFile()
  {
    std::wstring exe(MAX_PATH, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    const auto folder = std::filesystem::path(exe).parent_path() / L"Data" / L"SKSE" / L"Plugins";
    std::filesystem::create_directories(folder);
    path_ = folder / L"versionlib-1-7-104-0.bin";
    std::vector<std::uint32_t> offsets(kCommandLineId + 1u);
    offsets.back() = static_cast<std::uint32_t>(reinterpret_cast<std::uint64_t>(&SkydiagRunCommandLine) -
                                                reinterpret_cast<std::uint64_t>(GetModuleHandleW(nullptr)));
    const std::uint32_t head[] = { 5, 1, 7, 104, 0 };
    const char name[64] = "SkyrimSE.exe";
    const std::uint32_t tail[] = { sizeof(void*), 0, static_cast<std::uint32_t>(offsets.size()) };
    std::ofstream out(path_, std::ios::binary);
    out.write(reinterpret_cast<const char*>(head), sizeof(head));
    out.write(name, sizeof(name));
    out.write(reinterpret_cast<const char*>(tail), sizeof(tail));
    out.write(
      reinterpret_cast<const char*>(offsets.data()), static_cast<std::streamsize>(offsets.size() * sizeof(offsets[0])));
    written_ = out.good();
  }
  AddressLibraryFile(const AddressLibraryFile&) = delete;
  AddressLibraryFile& operator=(const AddressLibraryFile&) = delete;
  ~AddressLibraryFile()
  {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
    auto folder = path_.parent_path();
    for (int i = 0; i < 3; ++i, folder = folder.parent_path()) {
      std::filesystem::remove(folder, ec);  // only when it is empty
    }
  }

  bool Written() const { return written_; }

private:
  std::filesystem::path path_;
  bool written_ = false;
};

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
  if (crash.written) {
    return EXCEPTION_EXECUTE_HANDLER;  // the first exception, after its handler failed
  }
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

void RunThroughHook(ConsoleHook hook, Console console, Crash& crash)
{
  volatile LONG done = 0;
  __try {
    hook(console, 0, &done);
  } __except (WriteCrashDump(GetExceptionInformation(), crash)) {
  }
}

// For a handler of a mod that fails while it handles the crash.
Crash* g_crash = nullptr;
int SeeFailureInHandler(EXCEPTION_POINTERS* pointers)
{
  return WriteCrashDump(pointers, *g_crash);
}

bool Has(const std::wstring& text, std::wstring_view part)
{
  return text.find(part) != std::wstring::npos;
}

// A folder for the dump and for copies of the stand-in DLL, loaded as mods.
class ModFolder
{
public:
  explicit ModFolder(std::filesystem::path standIn)
    : standIn_(std::move(standIn)), path_(MakeTempDir(L"skydiag_console_command_crash_e2e"))
  {}
  ModFolder(const ModFolder&) = delete;
  ModFolder& operator=(const ModFolder&) = delete;
  ~ModFolder()
  {
    for (const auto mod : mods_) {
      FreeLibrary(mod);
    }
    std::error_code ec;  // a scanner may still hold the new dump
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& Path() const { return path_; }

  // An exported function of the mod with this file name.
  void* Function(const wchar_t* mod, const char* name)
  {
    const auto file = path_ / mod;
    if (!std::filesystem::exists(file)) {
      std::filesystem::copy_file(standIn_, file);
      mods_.push_back(LoadLibraryW(file.c_str()));
      Require(mods_.back() != nullptr, "The stand-in DLL must load");
    }
    void* const function = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(file.c_str()), name));
    Require(function != nullptr, "The stand-in DLL must export its functions");
    return function;
  }

private:
  std::filesystem::path standIn_;
  std::filesystem::path path_;
  std::vector<HMODULE> mods_;
};

skydiag::dump_tool::AnalysisResult Analyze(
  const Crash& crash, const std::filesystem::path& folder, bool useCrashLogger = false)
{
  if (!crash.written) {
    std::fprintf(stderr, "dump failed: %ls\n", crash.error.c_str());
  }
  Require(crash.written, "The crash dump must be written");
  skydiag::dump_tool::AnalyzeOptions opt{};
  opt.language = skydiag::dump_tool::i18n::Language::kEnglish;
  opt.output_dir = folder.wstring();
  opt.use_crash_logger = useCrashLogger;
  skydiag::dump_tool::AnalysisResult r{};
  std::wstring err;
  Require(skydiag::dump_tool::AnalyzeDump(crash.dump.wstring(), folder.wstring(), opt, r, &err), "AnalyzeDump failed");
  for (const auto& frame : r.stackwalk_display_frames) {
    std::fprintf(stderr, "  %ls\n", frame.c_str());
  }
  std::fprintf(stderr, "command %s (%s) of %ls, quick answer: %ls | %ls | %ls\n", r.console_command.name.c_str(),
    r.console_command.alias.c_str(), r.console_command_module.c_str(), r.quick_answer.headline.c_str(),
    r.quick_answer.context_note.c_str(), r.quick_answer.how_it_crashed.c_str());
  return r;
}

void TestCrashInsideAConsoleCommand(const std::filesystem::path& standIn)
{
  ModFolder folder(standIn);
  const auto hook = reinterpret_cast<ConsoleHook>(folder.Function(L"ConsoleHook.dll", "SkydiagFakePluginDraw"));
  g_leftover = folder.Function(L"OtherMod.dll", "SkydiagFakePluginDraw");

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
  crash.dump = folder.Path() / L"SkyrimDiag_Crash_20261223_005328_342.dmp";
  RunThroughHook(hook, &RunConsoleCommand, crash);
  std::memcpy(static_cast<void*>(&object), &table, sizeof(table));
  const auto r = Analyze(crash, folder.Path());
  Require(crash.record.ExceptionAddress == nullptr, "The table's zeros send the call to 0");

  Require(r.console_command.name == "CenterOnCell" && r.console_command.alias == "COC" && r.console_command_module.empty(),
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
}

// The log Crash Logger would write for the crash, from the call stack that the
// analyzer read. An object on the stack belongs to a plugin.
void WriteCrashLoggerLog(const std::filesystem::path& path, const skydiag::dump_tool::AnalysisResult& r)
{
  std::ofstream log(path, std::ios::binary);
  const auto address = [&](std::uint64_t pc, const std::wstring& module) {
    char text[MAX_PATH + 40]{};
    const auto base = reinterpret_cast<std::uint64_t>(GetModuleHandleW(module.c_str()));
    std::snprintf(text, sizeof(text), "0x%llX %ls+%07llX", static_cast<unsigned long long>(pc), module.c_str(),
      static_cast<unsigned long long>(pc - base));
    return std::string(text);
  };
  log << "CRASH TIME: 2097-07-13 12:00:04\r\nCrashLoggerSSE v1.27.0\r\n\r\n"
      << "Unhandled exception \"EXCEPTION_ACCESS_VIOLATION\" at " << address(r.exc_addr, r.fault_module_filename)
      << "\tmov eax, [rax]\r\n"
      << "\t Exception Thread ID: " << r.exc_tid << " \t\r\n\r\n\t PROCESS INFO: \t\r\n\t Process ID: " << r.pid
      << " \t\r\n\r\nPROBABLE CALL STACK:\r\n";
  for (std::size_t i = 0; i < r.stackwalk_primary_pcs.size(); ++i) {
    log << "\t[ " << i << "] " << address(r.stackwalk_primary_pcs[i], r.stackwalk_primary_modules[i]) << "\r\n";
  }
  log << "\r\nPOSSIBLE RELEVANT OBJECTS:\r\n\tRSI: (Character*) [0xABCD0001] (\"OtherActor.esp\")\r\n\r\nREGISTERS:\r\n";
  log.close();
  Require(log.good(), "The Crash Logger log must be written");
}

// Runs the line below the mod that hooked the console, and reads the dump.
void CheckConsoleLine(
  const std::filesystem::path& standIn,
  const std::function<CommandLine(ModFolder& folder)>& line,
  const std::function<void(const skydiag::dump_tool::AnalysisResult&)>& check,
  bool withCrashLogger = false)
{
  ModFolder folder(standIn);
  const auto hook = reinterpret_cast<ConsoleHook>(folder.Function(L"ConsoleHook.dll", "SkydiagFakePluginDraw"));
  g_line = line(folder);
  Crash crash{};
  g_crash = &crash;
  crash.dump = folder.Path() / L"SkyrimDiag_Crash_20970713_120000_000.dmp";
  RunThroughHook(hook, &RunConsoleLine, crash);
  auto r = Analyze(crash, folder.Path());
  if (withCrashLogger) {
    WriteCrashLoggerLog(folder.Path() / L"crash-2097-07-13-12-00-04.log", r);
    r = Analyze(crash, folder.Path(), /*useCrashLogger=*/true);
    Require(r.crash_logger_pairing_confidence == "high" && !r.crash_logger_pairing_ambiguous, "the log is of this crash");
  }
  Require(r.console_command_frame.has_value() && r.console_command.name.empty(),
    "the game was running a command that its file does not name");
  Require(r.console_command_passers == std::vector<std::wstring>{ L"ConsoleHook.dll" },
    "the mod below the game's function handed the command on");
  Require(std::ranges::none_of(r.suspects, [](const auto& s) { return s.module_filename == L"ConsoleHook.dll"; }),
    "and is no suspect");
  check(r);
}

// The crash is inside the mod that has the command. It is one that hooks the
// game in many places, and here it was at work itself.
void TestCrashInsideAModsConsoleCommand(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  CheckConsoleLine(standIn,
    [&](ModFolder& folder) {
      return CommandLine{ folder.Function(L"hdtsmp64.dll", "SkydiagFakePluginCommand"), nullptr,
        const_cast<LONG*>(&state) };
    },
    [](const skydiag::dump_tool::AnalysisResult& r) {
      Require(r.console_command_module == L"hdtsmp64.dll", "the mod whose command it was");
      Require(r.quick_answer.suspect_file == L"hdtsmp64.dll" && r.quick_answer.case_id != "hook_framework",
        "the answer names it, and not as a bystander");
      Require(r.suspects.size() == 1u &&
                r.suspects[0].confidence_level == skydiag::dump_tool::i18n::ConfidenceLevel::kHigh,
        "it counts in full: the crash is in its own code");
      Require(Has(r.quick_answer.context_note, L"The game was running a console command of hdtsmp64.dll"),
        "the quick answer tells what the game was doing");
    });
}

// The same with Crash Logger's log: its frames count for the mod as they do for
// any other. An object of another mod on the stack does not come before it.
void TestCrashInsideAModsConsoleCommandWithALog(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  CheckConsoleLine(standIn,
    [&](ModFolder& folder) {
      return CommandLine{ folder.Function(L"hdtsmp64.dll", "SkydiagFakePluginCommand"), nullptr,
        const_cast<LONG*>(&state) };
    },
    [](const skydiag::dump_tool::AnalysisResult& r) {
      Require(!r.crash_logger_object_refs.empty() && r.crash_logger_object_refs[0].esp_name == L"OtherActor.esp",
        "the log names another mod's object");
      Require(r.crash_logger_direct_fault_eligible && r.crash_logger_direct_fault_module == L"hdtsmp64.dll" &&
                r.crash_logger_first_actionable_probable_eligible &&
                r.crash_logger_first_actionable_probable_module == L"hdtsmp64.dll",
        "the log's frames of the mod count");
      Require(!r.actionable_candidates.empty() && r.actionable_candidates[0].module_filename == L"hdtsmp64.dll" &&
                r.quick_answer.suspect_file == L"hdtsmp64.dll",
        "the mod whose command it was comes first");
    },
    /*withCrashLogger=*/true);
}

// The command's mod called into the game and the crash came there. The table
// does not have that function, so the mod did not hand a command on.
void TestCrashInTheGameBelowAModsCommand(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  CheckConsoleLine(standIn,
    [&](ModFolder& folder) {
      return CommandLine{ folder.Function(L"hdtsmp64.dll", "SkydiagFakePluginDraw"),
        reinterpret_cast<void*>(&UnlistedCommand), nullptr, const_cast<LONG*>(&state) };
    },
    [](const skydiag::dump_tool::AnalysisResult& r) {
      Require(r.console_command_module == L"hdtsmp64.dll" && r.quick_answer.suspect_file == L"hdtsmp64.dll",
        "the mod called the game for its own command");
    });
}

// A mod that hooked the call hands a command of the game on. Its function is in
// the table, for two commands: no name, and still the game's.
void TestAHookedCallOfAGameCommand(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  CheckConsoleLine(standIn,
    [&](ModFolder& folder) {
      return CommandLine{ folder.Function(L"CallHook.dll", "SkydiagFakePluginDraw"), reinterpret_cast<void*>(&DrawGraph),
        nullptr, const_cast<LONG*>(&state) };
    },
    [](const skydiag::dump_tool::AnalysisResult& r) {
      Require(r.console_command_module.empty(), "the command is not the mod's");
    });
}

// ADR-0039: a handler of another mod saw the crash first and failed itself. Its
// frames are on the same call stack, above the exception it handled.
void TestAHandlerThatFailsAboveAModsCommand(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  PVOID handler = nullptr;
  CheckConsoleLine(standIn,
    [&](ModFolder& folder) {
      reinterpret_cast<void (*)(int (*)(EXCEPTION_POINTERS*))>(
        folder.Function(L"Handler.dll", "SkydiagFakePluginSetFailure"))(&SeeFailureInHandler);
      handler = AddVectoredExceptionHandler(
        1, reinterpret_cast<PVECTORED_EXCEPTION_HANDLER>(folder.Function(L"Handler.dll", "SkydiagFakePluginHandler")));
      Require(handler != nullptr, "AddVectoredExceptionHandler failed");
      return CommandLine{ folder.Function(L"hdtsmp64.dll", "SkydiagFakePluginCommand"), nullptr,
        const_cast<LONG*>(&state) };
    },
    [&](const skydiag::dump_tool::AnalysisResult& r) {
      RemoveVectoredExceptionHandler(handler);
      Require(r.exc_code == 0xE0505050u && r.earlier_exception.detected &&
                r.earlier_exception.handler_only_modules == std::vector<std::wstring>{ L"Handler.dll" },
        "the reported exception is the handler's");
      Require(r.console_command_module == L"hdtsmp64.dll" && r.quick_answer.suspect_file == L"hdtsmp64.dll",
        "the mod whose command failed first");
    });
}

// A command of the game that no table names is still a command: the mod that
// hooked the console is no suspect.
void TestCrashInsideAnUnlistedCommand(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  CheckConsoleLine(standIn,
    [&](ModFolder&) {
      return CommandLine{ reinterpret_cast<void*>(&UnlistedCommand), nullptr, const_cast<LONG*>(&state) };
    },
    [](const skydiag::dump_tool::AnalysisResult& r) {
      Require(r.console_command_module.empty() && r.suspects.empty() && r.quick_answer.suspect_file.empty(),
        "the game's own code was at work");
      Require(Has(r.quick_answer.context_note, L"The game was carrying out a console command,"), "without a name");
    });
}

// Two mods next to the game's function: one has the command, or hooked the
// call and handed it to the other. Whose command it is stays open.
void TestTwoModsAtTheCommandCall(const std::filesystem::path& standIn)
{
  volatile LONG state = 0;
  CheckConsoleLine(standIn,
    [&](ModFolder& folder) {
      return CommandLine{ folder.Function(L"CallHook.dll", "SkydiagFakePluginDraw"),
        folder.Function(L"CommandMod.dll", "SkydiagFakePluginCommand"), nullptr, const_cast<LONG*>(&state) };
    },
    [](const skydiag::dump_tool::AnalysisResult& r) {
      Require(r.console_command_module.empty(), "no claim about whose command it is");
      Require(r.quick_answer.suspect_file == L"CommandMod.dll", "the mod it crashed in is the suspect");
    });
}

}  // namespace

int wmain(int argc, wchar_t** argv)
{
  try {
    Require(argc == 2, "Usage: SkyrimSE.exe <stand-in DLL>");
    const AddressLibraryFile addressLibrary;
    Require(addressLibrary.Written(), "The Address Library file must be written");
    TestCrashInsideAConsoleCommand(argv[1]);
    TestCrashInsideAModsConsoleCommand(argv[1]);
    TestCrashInsideAModsConsoleCommandWithALog(argv[1]);
    TestCrashInTheGameBelowAModsCommand(argv[1]);
    TestAHookedCallOfAGameCommand(argv[1]);
    TestAHandlerThatFailsAboveAModsCommand(argv[1]);
    TestCrashInsideAnUnlistedCommand(argv[1]);
    TestTwoModsAtTheCommandCall(argv[1]);
    return 0;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "%s\n", ex.what());
    return 1;
  }
}
