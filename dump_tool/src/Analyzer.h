#pragma once

#include "Bucket.h"
#include "BsaIndex.h"
#include "ConsoleCommand.h"
#include "CrashHistory.h"
#include "DisplayChanges.h"
#include "DumpIdentity.h"
#include "EarlierException.h"
#include "FaultInstruction.h"
#include "FreedHook.h"
#include "GraphicsInjectionDiag.h"
#include "PluginRules.h"
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "I18nCore.h"
#include "QuickAnswer.h"
#include "SignatureDatabase.h"

namespace skydiag::dump_tool {

struct EvidenceItem
{
  i18n::ConfidenceLevel confidence_level = i18n::ConfidenceLevel::kUnknown;
  std::wstring confidence;  // "높음/중간/낮음"
  std::wstring title;
  std::wstring details;
  // About the installation rather than this incident (a plugin slot limit,
  // DLLs SKSE did not load, files two mods provide, the capture profile): the
  // text report lists these apart, after the checklist, as they repeat.
  bool setup_note = false;
};

struct IncidentSecondFault
{
  std::uint32_t code = 0;
  std::uint64_t address = 0;
  std::uint32_t tid = 0;
  std::string dump_filename;
  std::string reason;
  bool resumed = false;
  std::wstring module_plus_offset;  // From A's dump module list.
  std::wstring module_filename;     // From A's dump module list; empty when no module holds the address.
  std::uint64_t module_offset = 0;
  std::wstring inferred_mod_name;   // The MO2 mod of that module, from its path.
  bool module_is_mod = false;       // Not Windows, the game, a hook framework, Crash Logger or a driver.
  // dump_filename is not beside A's dump any more (retention may have deleted it).
  bool dump_missing = false;
  // dump_filename is a file beside A's dump (checked, not just "not missing").
  bool dump_present = false;
  // How long after A's crash marker B reached the top-level filter: the QPC
  // the helper wrote in the record beside B's dump, on A's blackbox clock.
  std::optional<double> seconds_after_first;
  // The paired Crash Logger log names B's location and thread, and not A's:
  // it is B's log.
  bool crash_logger_log_is_second = false;
};

// ADR-0010: an object that a crash register or the top of the crash stack
// points at, read from the memory the helper added to the dump.
struct DumpObject
{
  std::wstring location;   // "RBX", "RSP+68"
  std::uint64_t address = 0;
  std::wstring type_name;  // "Character", "RE::Foo"
  std::wstring module;     // module holding the RTTI (SkyrimSE.exe or a plugin DLL)
  bool is_form = false;
  std::uint32_t form_id = 0;
  std::uint8_t form_type = 0;
  std::vector<std::wstring> source_files;  // plugin files, in load order
  // TESFullName; a reference takes its base object's. "DynamicArmor.ResetVariant"
  // for a Papyrus native function (shared/SkyrimDiagNativeFunction.h).
  std::wstring name;
  // For a reference: the base object it places (an NPC for a Character).
  bool has_base_object = false;
  std::wstring base_type_name;  // "TESNPC"
  std::uint32_t base_form_id = 0;
  std::vector<std::wstring> base_source_files;
  // When the base is a temporary NPC the game made for a leveled list: the
  // NPC it was rolled from (ExtraLeveledCreature, shared/SkyrimDiagExtraData.h),
  // which names the plugin. Dumps whose helper did not follow it have none.
  bool has_leveled_original = false;
  std::wstring leveled_original_type_name;  // "TESNPC"
  std::uint32_t leveled_original_form_id = 0;
  std::vector<std::wstring> leveled_original_files;
  std::uint32_t relevance = 0;  // Crash Logger's location + type weights
  // An AI package (shared/SkyrimDiagPackage.h): its type, the package it was
  // made from (which names the plugin when the game made this one at run
  // time), and its data entries. Dumps whose helper did not follow the links
  // have none of it.
  bool is_package = false;
  std::uint8_t package_type = 0;  // PACKAGE_PROCEDURE_TYPE
  bool package_has_template = false;
  std::uint32_t package_template_form_id = 0;
  std::vector<std::wstring> package_template_files;
  bool package_has_data = false;
  std::uint16_t package_data_count = 0;  // as the package says
  std::vector<std::wstring> package_data_types;  // "Bool", "Location", ...; "?" for an entry that is no object
};

// ADR-0010 addendum (2026-10-22): the objects one thread of a freeze or
// manual capture pointed at (shared/SkyrimDiagHangObjectThreads.h picks the
// threads), read from the memory the helper added. A clue to what the stuck
// work was handling, never a cause on its own.
struct FreezeThreadObjects
{
  std::uint32_t tid = 0;
  // main / wait_chain / lock_owner / blocked_thread / engine_spin / engine_lock_deadlock / running,
  // in that order; a thread can hold several.
  std::vector<std::string> roles;
  std::vector<DumpObject> objects;  // DumpObjects order (most relevant first)
};

struct SuspectItem
{
  i18n::ConfidenceLevel confidence_level = i18n::ConfidenceLevel::kUnknown;
  std::wstring confidence;  // "높음/중간/낮음"
  std::wstring module_filename;
  std::wstring module_path;
  std::wstring inferred_mod_name;  // best-effort (MO2 mods\<modname>\...)
  std::uint32_t score = 0;  // weighted callstack/pointer score (heuristic; not a hit count)
  std::optional<std::size_t> first_depth;  // shallowest frame depth on stackwalk (unset for pointer scans)
  std::wstring reason;
};

struct ActionableCandidate
{
  i18n::ConfidenceLevel confidence_level = i18n::ConfidenceLevel::kUnknown;
  std::wstring confidence;
  std::string status_id;  // cross_validated / related / reference_clue / conflicting
  std::wstring display_name;
  std::wstring primary_identifier;
  std::wstring secondary_label;
  std::wstring plugin_name;
  std::wstring mod_name;
  std::wstring module_filename;
  std::wstring explanation;
  std::vector<std::string> supporting_families;
  std::vector<std::string> conflicting_families;
  std::uint32_t score = 0;
  // Weight of the actionable_stack family alone (0 without it); score also
  // counts history and first-chance context.
  std::uint32_t stack_weight = 0;
  std::uint32_t family_count = 0;
  bool cross_validated = false;
  bool has_conflict = false;
  // The callstack alone supports it strongly enough to lead
  // (CandidateHasStandaloneCallstackSupport); written to the summary so the
  // viewer labels and words it as the report does.
  bool standalone_callstack = false;
};

struct FreezeRelatedCandidate
{
  i18n::ConfidenceLevel confidence_level = i18n::ConfidenceLevel::kUnknown;
  std::wstring confidence;
  std::wstring display_name;
};

struct BlackboxFreezeSummary
{
  bool has_context = false;
  bool loading_window = false;
  std::uint32_t recent_module_loads = 0;
  std::uint32_t recent_module_unloads = 0;
  std::uint32_t recent_thread_creates = 0;
  std::uint32_t recent_thread_exits = 0;
  std::uint32_t module_churn_score = 0;
  std::uint32_t thread_churn_score = 0;
  std::vector<std::wstring> recent_non_system_modules;

  // Game state at the capture (ADR-0009). Independent of has_context, which
  // only covers module/thread churn.
  std::vector<std::wstring> open_menus;     // game menus open at the last event, oldest first
  double seconds_since_load_end = -1.0;     // -1 when no load finished in the recorded window
  double pause_gap_seconds = 0.0;           // longest main-thread gap of 5+ minutes (PC asleep / minimized)
  double pause_gap_ended_seconds_before = 0.0;
};

// ADR-0022: the blackbox recorded a request to close the game before this
// crash: the game's quit flag (Quit, qqq, a forced quit) at any time before
// it; Alt+F4 seen by the keys, the window's X button or a close message at
// most kForcedCloseCrashWindowMs before it. It is an error during a forced
// close, not a CTD: kept out of the crash history like a clean exit, but
// analyzed in full.
struct ForcedCloseInfo
{
  bool detected = false;
  std::string kind;  // alt_f4 / window_close / close_message / game_quit / forced_quit (CloseRequestKindId)
  double seconds_before_crash = 0.0;  // from that request; past 10 s only when from_quit_flag
  bool from_quit_flag = false;  // true when Main::quitGame became set (no time window applies)
};

// ADR-0041: the error happened while Windows was ending the game's process
// (ExitProcess unloading the DLLs), and who called for that end.
struct ProcessExitInfo
{
  enum class Initiator { kUnknown, kGame, kModule };

  bool detected = false;
  Initiator initiator = Initiator::kUnknown;
  std::wstring initiator_module;
  std::wstring initiator_mod;
  bool during_startup = false;
};

// ADR-0035: a quit flag counts as shutdown unless the stall already
// crossed the capture threshold before the flag appeared.
struct QuitBeforeFreezeInfo
{
  bool detected = false;
  std::string kind;  // game_quit / forced_quit (CloseRequestKindId)
};

struct FreezeCloseContext
{
  std::string relation;  // quit_within_threshold / quit_time_unknown / close_after_stall / close_only
  std::string kind;
  bool quit_flag = false;
  std::optional<double> seconds_after_heartbeat;
  std::uint32_t threshold_sec = 0;
};

// ADR-0025: the save the newest load started with (SaveLoadStart), and the
// crashes crash_history.json holds from loading the same save.
struct SaveLoadInfo
{
  bool seen = false;         // a SaveLoadStart is in the blackbox (and no new game after it)
  bool in_progress = false;  // no SaveLoadEnd after it: captured before the load finished
  std::wstring name;         // the save's name, up to its first 23 bytes
  std::string key;           // 16 hex digits of SaveNameKey, empty without a name; what history entries match
  // One load attempt: the game session (pid and the blackbox's start time)
  // and this SaveLoadStart's place in the event ring. A freeze captured
  // during the load and the crash that ended it share it; loading the save
  // again gives a new one. Empty without a session.
  std::string attempt_key;
  std::uint32_t start_event = 0;  // EventRow::i of the SaveLoadStart
  // While in progress: from the load's start to the Crash event (timed_to_crash),
  // or else to the newest event, which a stuck game may have stopped writing.
  double seconds_loading = 0.0;
  bool timed_to_crash = false;
  // From crash_history.json, counted up to this dump's own entry (later crashes left out).
  std::size_t earlier_crashes = 0;     // earlier failed loads of the same save
  std::size_t crash_places = 0;        // distinct known failure places, including this capture
  bool all_places_known = true;       // false when a counted failure has no comparable location
  // Failed loads of other saves after the first of them, or in the day before it.
  std::size_t other_save_crashes = 0;
  // While in progress: another save that finished loading in the day before
  // this capture, newest first (ADR-0025, 2026-11-06). loaded_saves.json,
  // which the helper keeps, says when; without it this session's blackbox
  // can still show one, with no time. Empty name when none is known.
  std::wstring other_loaded_name;
  std::uint64_t other_loaded_unix = 0;  // 0 when only the blackbox showed it
  bool other_loaded_this_session = false;
  // CrashHistory::SaveLoadHistoryFingerprint of the history these counts came
  // from; empty when no history was read for them.
  std::string history_fingerprint;
};

struct FirstChanceSummary
{
  bool has_context = false;
  std::uint32_t recent_count = 0;
  std::uint32_t unique_signature_count = 0;
  std::uint32_t loading_window_count = 0;
  std::uint32_t repeated_signature_count = 0;
  std::vector<std::wstring> recent_non_system_modules;
};

struct HangThreadModuleConsensus
{
  bool has_consensus = false;
  std::uint32_t main_thread_id = 0;
  std::wstring module_filename;
  std::uint32_t matching_thread_count = 0;
  std::uint32_t stable_thread_count = 0;
  bool os_lock_cycle_proven = false;
};

// ADR-0016: a crash on an int3 in a hook stub that the dump shows complete,
// so the stub was still being written when another thread ran the hooked
// call (HookStubRace.h).
struct HookStubRaceInfo
{
  bool detected = false;
  std::uint64_t stub_address = 0;  // the exception address
  std::uint64_t target = 0;        // where the stub jumps now
  std::wstring target_module;      // the plugin whose hook it is
  std::wstring target_module_path;
  std::wstring target_mod_name;    // MO2 mod name, when known
  std::uint64_t target_offset = 0;
  // The patched game call that entered the stub ("SkyrimSE.exe+0xcd8fbb"),
  // when the return address on the stack shows it; empty otherwise.
  std::wstring call_site;
};

// The game main thread parked in a Win32 modal loop (MessageBox / DialogBox /
// TaskDialog). Its stack then only shows bystander modules, so plugin
// attribution must come from the dialog itself, never from stack density.
struct ModalDialogWaitInfo
{
  bool detected = false;
  bool window_evidence = false;  // helper saw a visible dialog owned by the main thread
  bool stack_evidence = false;   // main-thread stack is a pure modal-wait chain
  std::uint32_t main_thread_id = 0;
  std::wstring wait_api;         // e.g. "user32.dll!MessageBoxW"
  std::wstring dialog_title;
  std::wstring dialog_text;
  std::wstring caller_module_filename;
  std::wstring caller_module_path;
  std::wstring caller_inferred_mod_name;
  // plugin / skse_runtime / hook_framework / game_exe / none
  std::string caller_kind = "none";
  // plugin_incompatible / address_library_missing / empty (from the dialog text)
  std::string address_library_issue;
  std::uint32_t other_thread_dialog_count = 0;
  // Only without a plugin or hook framework caller: the one loaded mod DLL
  // (not a system or game module) the dialog's title, else its text, names.
  std::wstring named_module_filename;
  std::wstring named_mod_name;      // MO2 mod name, when known
  std::string named_module_source;  // title / text / empty
  // High when the title is exactly that DLL's name or the text says the
  // plugin does not support this game version (Address Library); else Medium.
  i18n::ConfidenceLevel named_module_level = i18n::ConfidenceLevel::kUnknown;
  bool named_module_version_issue = false;
  // When no single DLL is picked: the loaded mod DLLs the dialog names (two or
  // more), and the DLL names it quotes that the game did not load.
  std::vector<std::wstring> named_loaded_modules;
  std::vector<std::wstring> named_unloaded_modules;
};

// What the game main thread was doing when a freeze was captured, read from the
// top of its stack (ADR-0009).
struct MainThreadWaitInfo
{
  // engine_wait: a sleep/wait called by the game executable
  // plugin_wait: a sleep/wait called by a plugin DLL
  // graphics_driver_wait: a wait inside the graphics driver or D3D/DXGI
  // graphics_driver_running: the same place with code executing (no wait API
  // on top), not called by a plugin itself
  // running: any other code was executing (no wait API on top)
  // unknown: the top frames could not be told apart; empty: not analyzed
  std::string kind;
  std::string wait_class;           // sleep / sync / empty
  // engine_wait only: gpu_query_poll when the engine was polling a Direct3D
  // query (ID3D11DeviceContext::GetData) in its Sleep loop, i.e. waiting for
  // the GPU; empty when the code is not known.
  std::string engine_wait_detail;
  std::wstring wait_api;            // e.g. "KERNELBASE.dll!SleepEx"
  std::wstring waiting_module;      // module that called the wait, or that was running
  std::wstring waiting_mod_name;
  std::vector<std::wstring> path_modules;  // plugin DLLs further down the stack, outermost last

  // engine_wait on a sync object only: a thread the game itself started (its
  // start address is in the game executable, e.g. a BSJobs job thread that
  // runs SKSE tasks) that was inside plugin code while the main thread waited.
  // The main thread waits for such threads every frame, so a plugin stuck on
  // one of them stops the game (seen with the crash tester, 2026-10-12).
  std::uint32_t blocked_thread_tid = 0;
  std::wstring blocked_module;
  std::wstring blocked_module_path;
  std::wstring blocked_mod_name;
  // waiting_in_plugin: the plugin called a sleep/wait
  // engine_call_from_plugin: engine code the plugin called was on top
  // running_in_plugin: plugin code was on top
  // engine_call_path: game engine code was running, with the plugin frames
  // kCallPathPluginDepth or more frames down: those plugins were only on the
  // thread's call path, so no plugin leads (HasBlockedGameThread is false)
  std::string blocked_state;
  std::wstring blocked_top;  // top frame, e.g. "KERNELBASE.dll!SleepEx"
  std::uint32_t blocked_thread_count = 0;  // game threads found in plugin code
  // True when WCT observed this thread and a pool peer actively Running
  // across both passes, and did not identify a lock owner.
  bool blocked_thread_wct_running = false;
  // engine_call_path only: the plugin DLLs on that thread's stack, innermost first.
  std::vector<std::wstring> blocked_path_modules;
  std::uint64_t wait_site_rva = 0;  // return into the module that called the wait
};

// engine_spin_nan: a thread (the one the main thread waits on, or the main
// thread itself) that WCT saw running (not waiting) in both passes, sitting
// in an engine floating-point compare loop whose compared
// register holds NaN. NaN compares unordered, so a loop such as
// "while (x < 0) x += 2*pi" never ends (2026-10-22 freeze, SkyrimSE.exe+0xd17465).
struct EngineSpinInfo
{
  // A float compare loop was found at the instruction pointer of such a thread.
  bool loop_found = false;
  // ...and its compared XMM register held NaN (the freeze state engine_spin_nan).
  bool nan_detected = false;
  std::uint32_t tid = 0;
  bool is_main_thread = false;
  std::wstring rip_module;          // e.g. "SkyrimSE.exe"
  std::uint64_t rip_offset = 0;
  std::string compare;              // comiss / ucomiss / comisd / ucomisd
  std::string nan_register;         // e.g. "xmm0"; empty without NaN
  std::uint64_t nan_bits = 0;       // the register's low lane
  std::uint32_t mxcsr = 0;
  // Plugin DLLs on that thread's stack (call path only), innermost first.
  std::vector<std::wstring> call_path_modules;
};

// The thread holding the lock (critical section or mutex) that the game main
// thread waits on, from WCT: main thread -> owned lock -> owner thread. The
// owner, not the modules on the main thread's stack, is where the stall is.
struct MainThreadLockOwnerInfo
{
  std::uint32_t tid = 0;  // 0: no owned lock in the main thread's chain, or no owner reported
  std::string lock_type;  // critical_section / mutex
  bool confirmed = false; // both WCT passes named this owner
  std::wstring thread_name;  // from the dump's ThreadNamesStream; empty when unnamed
  // The first module on top of its stack that is not a Windows DLL (graphics
  // drivers count), e.g. "nvwgf2umx.dll"; empty when the walk found none.
  std::wstring top_module;
  std::wstring top_module_path;
  std::wstring top_mod_name;
  // True for Windows-loaded system/runtime modules; DescribeLockOwnerFrames
  // copies frame.is_system so a game-folder proxy (ENB/ReShade d3d11.dll) is
  // not mistaken for the Windows DirectX runtime.
  bool top_module_is_system = true;
  std::vector<std::wstring> top_frames;  // innermost first, "module!symbol+0x.." or "module"
  // WCT: blocked with no wait object of its own (every pass).
  bool blocked_without_wait_object = false;
  bool context_switches_stable = false;
  // after_syscall: the bytes before its instruction pointer are a syscall
  // (0F 05), so it waits in the kernel; not_after_syscall: they are not, so a
  // blocked thread there was stopped from outside; empty: code not readable.
  std::string ip_state;
};

// One thread of a deadlock: it waits on a lock the next thread holds, and the
// last thread on a lock the first one holds.
struct WaitCycleThread
{
  std::uint32_t tid = 0;
  std::string lock_type;     // critical_section / mutex / other; empty when WCT did not say
  std::wstring thread_name;  // from the dump's ThreadNamesStream; empty when unnamed
  // The first mod DLL its call stack points to; empty when the walk found none.
  std::wstring module_filename;
  std::wstring mod_name;
  // The mod only called the engine or driver code that waited (ADR-0009): seen
  // there, but none to check.
  bool call_path_only = false;
};

// ADR-0054: the deadlocks WCT read in a freeze, and where the game main thread
// stood. The threads in them are what the freeze is about; modules on another
// thread's stack are not.
struct WaitCycleInfo
{
  enum class MainThread : std::uint8_t
  {
    kUnknown,     // the capture does not say which thread is the main thread
    kInCycle,
    kBehindCycle, // its own wait chain runs into one of them
    kNotLinked,   // WCT shows no wait from it to them
  };
  std::vector<std::vector<WaitCycleThread>> cycles;  // empty: no deadlock
  MainThread main_thread = MainThread::kUnknown;
};

// crash_logger_thread_dump_deadlock: Crash Logger's thread dump suspended a
// thread (the main thread's lock owner) that held a lock the dump's own PDB
// loading then needed, so it never resumed it.
struct CrashLoggerThreadDumpDeadlockInfo
{
  bool detected = false;
  // The non-main thread with Crash Logger return addresses on its stack.
  std::uint32_t crash_logger_tid = 0;
  std::wstring crash_logger_module;  // CrashLogger.dll / CrashLoggerSSE.dll
  // The paired Crash Logger thread dump stopped early (fewer thread records
  // than "Total Threads", or no [CURRENT THREAD] record).
  bool thread_dump_truncated = false;
  std::uint32_t thread_dump_records = 0;
  std::uint32_t thread_dump_total_threads = 0;
  bool thread_dump_before_capture = false;  // the thread dump started before this capture
  // The freeze began after the thread dump started, and the log was last
  // written before the capture (both required).
  bool freeze_started_after_thread_dump = false;
  bool thread_dump_stopped_before_capture = false;
};

// ADR-0021: a frame as module + offset ("SkyrimSE.exe" + 0x132c5a).
struct GameFrameRef
{
  std::wstring module;
  std::uint64_t offset = 0;
};

struct FrameRegisters
{
  bool valid = false;
  std::uint64_t pc = 0, sp = 0;
  std::array<std::uint64_t, 8> regs{};  // game_locks::kRegisterNames order
};

struct GameLockHolderFrame
{
  GameFrameRef frame;
  std::optional<std::uint64_t> id;
  std::uint64_t id_offset = 0;
};

struct GameLockWaitTarget
{
  bool known = false;
  std::string function;
  std::string register_name;
  std::uint64_t address = 0;
  std::optional<std::uint64_t> rva;
  std::string state;  // write / read / free / invalid / unreadable
  std::uint32_t writer_tid = 0;
  std::uint32_t count = 0;
  GameFrameRef caller;
};

// A held engine lock that a game thread waiting in a delay may be waiting
// on: a value in its non-volatile registers or stack top that points at the
// game's writable data (kept in the dump by the helper) where a BSSpinLock or
// a BSReadWriteLock held for write by another thread of the dump sits.
struct GameLockCandidate
{
  std::wstring location;  // "RBX", "RSP+88"
  std::optional<std::uint64_t> rva;  // only in the game executable
  std::string kind;                 // spin / rw_write / rw_read
  std::uint32_t owner_tid = 0;
  std::uint32_t count = 0;     // lock count (spin) or write depth
  bool owner_waiting = false;  // the owner is a game thread waiting in a delay too
  std::uint64_t address = 0;
  std::string evidence = "stack_value";
  std::optional<GameLockHolderFrame> holder_frame;
};

// A game thread waiting in a delay (Sleep) called by the game executable,
// which is how the engine's spin and read/write locks wait.
struct GameLockWaitThread
{
  std::uint32_t tid = 0;
  bool is_main_thread = false;
  std::wstring wait_module;  // the frame that called the sleep: the game executable
  std::uint64_t wait_offset = 0;
  // From that frame down, innermost first (signature anchors).
  std::vector<GameFrameRef> frames;
  std::vector<GameLockCandidate> candidates;  // the helper's order
  GameLockWaitTarget wait_lock;
  std::vector<GameLockCandidate> confirmed_candidates;
  bool lock_only_thread = false;  // outside the ADR-0021 signature inputs
};

// engine_lock_deadlock: game threads deadlocked on the engine's own locks.
// Either a wait-for cycle read from the lock memory (each thread waits on a
// lock the next one holds), or a known deadlock pattern whose stacks and lock
// memory a signature matched (crash_signatures.json, game_lock_threads).
struct EngineLockDeadlockInfo
{
  struct Link
  {
    std::uint32_t tid = 0;  // waits on the lock...
    std::optional<std::uint64_t> lock_rva;
    std::string kind;            // spin / rw_write / rw_read
    std::uint32_t owner_tid = 0;  // ...which this thread holds (the next link's tid)
    std::uint64_t lock_address = 0;
    std::string held_as;  // write / read
    std::string evidence;
    std::optional<GameLockHolderFrame> holder_frame;
    GameFrameRef caller;  // bucket location for a heap lock
    std::string wants;  // requested read/write access, independent of held_as
  };
  struct Bystander
  {
    std::uint32_t tid = 0;
    std::uint64_t lock_address = 0;
    std::optional<std::uint64_t> lock_rva;
    std::string wants;
  };
  bool detected = false;
  std::wstring module;  // the game executable the lock RVAs are in
  std::vector<Link> cycle;
  std::string known_pattern;               // signature id, when one matched
  std::vector<std::uint32_t> pattern_tids;  // the threads it matched, in its order
  std::string kind;  // cycle / known_pattern / confirmed_cycle
  std::vector<std::uint32_t> participants;
  std::vector<Bystander> bystanders;
};

struct FreezeAnalysisResult
{
  // state ids: modal_dialog_wait / crash_logger_thread_dump_deadlock / engine_lock_deadlock /
  // deadlock_likely / synchronization_stall_likely / loader_stall_likely / lock_owner_wait /
  // engine_spin_nan / freeze_candidate / freeze_ambiguous
  bool has_analysis = false;
  i18n::ConfidenceLevel confidence_level = i18n::ConfidenceLevel::kUnknown;
  std::wstring confidence;
  std::string state_id;
  std::string support_quality;
  std::vector<std::wstring> primary_reasons;
  std::vector<FreezeRelatedCandidate> related_candidates;
  BlackboxFreezeSummary blackbox_context;
  FirstChanceSummary first_chance_context;
  HangThreadModuleConsensus thread_module_consensus;
};

// lock_owner_wait and crash_logger_thread_dump_deadlock: the stall is on the
// thread holding the lock the main thread waits on (or on Crash Logger, which
// suspended it), so candidates from the main thread's stack are bystanders.
inline bool IsLockOwnerFreezeState(std::string_view stateId)
{
  return stateId == "lock_owner_wait" || stateId == "crash_logger_thread_dump_deadlock";
}

struct EventRow
{
  std::uint32_t i = 0;
  double t_ms = 0.0;
  std::uint32_t tid = 0;
  std::uint16_t type = 0;
  std::wstring type_name;
  std::uint64_t a = 0;
  std::uint64_t b = 0;
  std::uint64_t c = 0;
  std::uint64_t d = 0;
  std::wstring detail;  // human-readable summary (e.g. "hitch=105.8s flags=Loading interval=100ms")
};

struct ResourceRow
{
  double t_ms = 0.0;
  std::uint32_t tid = 0;
  std::wstring path;  // e.g. "meshes\\foo\\bar.nif" (normalized best-effort)
  std::wstring kind;  // e.g. "nif/hkx/tri"
  std::vector<std::wstring> providers;  // MO2 providers (mods/overwrite) best-effort
  bool is_conflict = false;  // providers.size() >= 2
  std::vector<BsaProvider> archive_providers;
};

struct BucketCorrelation
{
  std::size_t count = 0;
  std::string first_seen;
  std::string last_seen;
};

struct BucketCandidateRepeat
{
  std::string candidate_key;
  std::size_t prior_count = 0;
};

// A loaded DLL that makes crash evidence unreliable (ProblematicModules.h).
struct ProblematicModule
{
  std::wstring filename;
  std::wstring name;
  std::wstring mod_name;  // MO2 mod folder, when the path shows one
};

// Memory at capture time. RAM and commit come from the dump's own
// SystemMemoryInfo and ProcessVmCounters streams (Windows writes them); VRAM
// comes from the helper's GPU memory stream.
struct MemorySnapshot
{
  bool has_system = false;
  std::uint64_t ram_total_bytes = 0;
  std::uint64_t ram_available_bytes = 0;
  std::uint64_t commit_used_bytes = 0;
  std::uint64_t commit_limit_bytes = 0;
  // Taken from a PSS snapshot, whose clone counts toward system commit while
  // the dump is written; no commit verdict then.
  bool commit_includes_snapshot_clone = false;

  bool has_process = false;
  std::uint64_t process_private_bytes = 0;  // the game's commit charge
  std::uint64_t process_working_set_bytes = 0;
  std::uint64_t process_peak_working_set_bytes = 0;

  // The adapter the game used most. Usage and budget are DXGI's
  // QueryVideoMemoryInfo numbers for the adapter's own memory, the same ones
  // Crash Logger prints as "GPU MEMORY".
  bool has_gpu = false;
  std::wstring gpu_name;
  std::uint64_t vram_usage_bytes = 0;
  std::uint64_t vram_budget_bytes = 0;
  std::uint64_t vram_dedicated_bytes = 0;
  std::uint64_t gpu_shared_usage_bytes = 0;
};

// ADR-0026: the display drivers' events in the Windows System log from the
// game's start to a freeze or manual capture, as the helper read them.
struct GpuDriverEventRow
{
  std::wstring provider;  // nvlddmkm, amdkmdag, igfx, ..., Display (TDR 4101)
  std::uint32_t id = 0;
  std::uint32_t level = 0;  // 1 critical, 2 error, 3 warning, 4 information
  std::uint64_t unix = 0;
  std::wstring message;
};

struct GpuDriverLog
{
  bool recorded = false;  // the helper read the log for this capture
  // The helper read it to the end: otherwise no event is not "none".
  bool complete = true;
  std::uint64_t since_unix = 0;
  std::uint64_t until_unix = 0;
  std::size_t total = 0;  // events in the window; `events` holds the newest of them
  std::vector<GpuDriverEventRow> events;  // oldest first
};

// One pass over the scripts that win in the captured profile.
struct ScriptScan
{
  std::size_t examined = 0;
  std::size_t skipped = 0;
  bool limited = false;
};

struct ScriptEvidence : ScriptScan
{
  std::wstring file;
  BsaProvider provider;
  std::size_t identifiers = 0;
  bool exact = false;
  bool ambiguous = false;
};

// Installed scripts, outside the faulting DLL's own mod, with code that calls
// the native function. Any of them may have made the call.
struct ScriptCallers : ScriptScan
{
  struct Mod
  {
    std::wstring name;
    std::vector<std::wstring> scripts;
  };
  std::wstring function;
  std::vector<Mod> mods;  // highest MO2 priority first
};

struct AnalysisResult
{
  i18n::Language language = i18n::DefaultLanguage();
  std::wstring dump_path;
  std::wstring out_dir;
  DumpIdentity dump_identity;
  // MINIDUMP_HEADER.TimeDateStamp, seconds since 1970 (UTC); 0 when unknown.
  std::uint64_t dump_capture_unix = 0;

  std::uint32_t pid = 0;
  std::uint64_t blackbox_start_qpc = 0;  // the session's start (SharedHeader::start_qpc)
  std::uint64_t blackbox_qpc_freq = 0;   // SharedHeader::qpc_freq; 0 when unknown
  std::uint32_t state_flags = 0;
  std::uint32_t blackbox_crash_seq = 0;
  std::uint32_t blackbox_exception_code = 0;
  std::uint32_t blackbox_faulting_tid = 0;
  std::uint64_t blackbox_exception_addr = 0;
  bool is_filtered_clean_exit = false;
  std::string clean_exit_dump_state;
  // Helper filter context: "process_exit" (exit code 0) or "late_recovery"
  // (the game kept running after the crash was captured).
  std::string clean_exit_filter_context;
  // ADR-0032: the plugin had reported the exception as not handled and never
  // took that back before the helper let the capture go.
  bool clean_exit_unhandled_signal_left_set = false;
  std::wstring clean_exit_evidence_filename;
  ForcedCloseInfo forced_close;
  ProcessExitInfo process_exit;
  QuitBeforeFreezeInfo quit_before_freeze;
  FreezeCloseContext freeze_close;
  SaveLoadInfo save_load;

  std::uint32_t exc_code = 0;
  std::uint32_t exc_flags = 0;
  bool crash_logger_freeze_dump_exception = false;
  // ADR-0045: a hardware fault on one of Crash Logger's own threads (a Crash
  // Logger return address near its stack base) while an automatic freeze dump
  // was being written. Crash Logger's own fault, not one in game code; the
  // stack and candidates stay as analysed, the answer says so.
  bool crash_logger_freeze_dump_fault = false;
  std::uint32_t exc_tid = 0;
  std::uint64_t exc_addr = 0;
  bool dump_missing_exception_thread = false;
  std::uint32_t dump_thread_count = 0;
  std::uint64_t fault_module_offset = 0;  // offset in fault module (if resolved)
  std::vector<std::uint64_t> exc_info;  // MINIDUMP_EXCEPTION.ExceptionInformation (best-effort)
  std::wstring crash_bucket_key;  // stable key for repeated CTD grouping (best-effort)
  std::uint32_t crash_bucket_version = 3;
  std::string game_version;  // best-effort game executable version (e.g. "1.5.97.0")

  std::wstring fault_module_path;      // full path if available
  std::wstring fault_module_filename;  // basename
  std::wstring fault_module_plus_offset;
  std::wstring inferred_mod_name;  // best-effort (MO2 mods\<modname>\...)
  // The fault module is a GPU vendor tool or overlay ("NVIDIA", ...), not a
  // mod (minidump::ExternalSoftwareName).
  std::wstring fault_module_external_software;

  // Optional: Crash Logger SSE/AE integration (best-effort)
  bool use_crash_logger = true;
  bool crash_logger_searched = false;
  bool crash_logger_recorded = false;
  std::string recorded_log_sha256;
  bool crash_logger_conflicting_reports = false;
  bool crash_logger_report_isolated = false;
  std::string crash_logger_log_sha256;
  std::string crash_logger_report_sha256;
  std::vector<AnalysisInputFile> crash_logger_candidates;
  std::string crash_logger_inventory_sha256;
  std::wstring crash_logger_log_path;
  std::wstring crash_logger_version;
  std::uint64_t crash_logger_pairing_time_delta_ms = 0;
  std::uint64_t crash_logger_pairing_runner_up_time_delta_ms = 0;
  std::uint32_t crash_logger_pairing_eligible_candidate_count = 0;
  std::uint32_t crash_logger_pairing_nearby_competitor_count = 0;
  std::string crash_logger_pairing_selected_kind;
  std::string crash_logger_pairing_confidence;
  bool crash_logger_pairing_same_directory = false;
  // True for nearby competing logs or when the log and dump disagree on location or PID.
  bool crash_logger_pairing_ambiguous = false;
  bool crash_logger_location_mismatch = false;
  bool crash_logger_process_mismatch = false;
  bool crash_logger_later_crash = false;
  // The paired log's exception location is in a mod DLL (checked against the
  // dump's module list; never Crash Logger, SKSE, external programs or Windows).
  bool crash_logger_exception_module_is_mod = false;
  std::uint32_t crash_logger_process_id = 0;
  std::uint32_t crash_logger_exception_tid = 0;
  std::vector<std::wstring> crash_logger_top_modules;  // e.g. "hdtSMP64.dll", "MuJointFix.dll"
  // The paired log is a Crash Logger thread dump: its thread records, its
  // "Total Threads" line (0 when absent) and whether it reached the
  // [CURRENT THREAD] record it writes last.
  bool crash_logger_is_thread_dump = false;
  std::uint32_t crash_logger_thread_dump_records = 0;
  std::uint32_t crash_logger_thread_dump_total_threads = 0;
  bool crash_logger_thread_dump_has_current_thread = false;
  bool crash_logger_pairing_log_time_from_name = false;
  // The paired log's time (its file name, else its last write) is not after the dump's.
  bool crash_logger_pairing_log_before_dump = false;
  // FILETIME (UTC); 0 when unknown: the log's start from its file name, its
  // last write, and the dump's time the pairing compared against.
  std::uint64_t crash_logger_log_name_time = 0;
  std::uint64_t crash_logger_log_last_write_time = 0;
  std::uint64_t crash_logger_pairing_dump_time = 0;
  std::wstring crash_logger_direct_fault_module;
  std::wstring crash_logger_first_actionable_probable_module;
  std::wstring crash_logger_probable_streak_module;
  std::uint32_t crash_logger_probable_streak_length = 0;
  std::size_t crash_logger_first_actionable_probable_depth = 0;
  std::size_t crash_logger_probable_streak_start_depth = 0;
  bool crash_logger_direct_fault_eligible = false;
  bool crash_logger_first_actionable_probable_eligible = false;
  bool crash_logger_probable_streak_eligible = false;
  std::uint32_t crash_logger_frame_signal_strength = 0;
  // Plugins whose frames only wrap the entry of the game thread that crashed
  // (ThreadEntryHooks.h), from Crash Logger's call stack and the stack walk.
  // They are left out of the suspects and of Crash Logger's frame signals.
  std::vector<std::wstring> thread_entry_hook_modules;
  // The shown thread's walk reached its start and had plugin frames, all of
  // them thread-entry hooks (no stack scan then; see Analyzer.CaptureInputs).
  bool stackwalk_only_thread_entry_hook_plugins = false;
  // ADR-0034: the shown thread's walk reached its start, and every frame is
  // the game's, a system module's, or a thread-entry hook's: no plugin is on
  // the path. For the crashing thread there is no stack scan then either.
  bool stackwalk_complete_without_plugin_frames = false;
  std::wstring crash_logger_cpp_exception_type;
  std::wstring crash_logger_cpp_exception_info;
  std::wstring crash_logger_cpp_exception_throw_location;
  std::wstring crash_logger_cpp_exception_module;
  // Object types Crash Logger names near the crash (crash_signatures.json
  // object_type_any), including ones with no plugin such as InstalledContent.
  std::vector<std::wstring> crash_logger_object_types;

  // CrashLogger: referenced game objects (ESP/ESM) at crash time
  struct CrashLoggerModReference {
    std::wstring esp_name;
    std::wstring best_object_type;
    std::wstring best_location;
    std::wstring object_name;
    std::wstring form_id;
    std::uint32_t ref_count = 0;
    std::uint32_t relevance_score = 0;
  };
  std::vector<CrashLoggerModReference> crash_logger_object_refs;
  // Same PID, exception thread, instruction address and walked prefix.
  // Missing symbols retain a slot. No addresses or source paths are exported.
  std::vector<std::wstring> matched_frame_functions;
  std::string matched_null_base;
  bool early_frame_conflict = false;
  bool ambiguous_spell_argument = false;
  std::vector<std::string> captured_plugin_dlls;
  struct RegisterResource {
    std::string location;
    std::wstring path;
    std::vector<std::wstring> providers;
    std::vector<BsaProvider> archive_providers;
  };
  BsaScan bsa_scan;
  ScriptEvidence script_evidence;
  ScriptCallers script_callers;
  std::vector<RegisterResource> register_resources;
  std::vector<ModuleBuild> matched_module_builds;
  std::vector<ModuleComparison> repeated_modules;
  // Crash Logger's own exception line: the original exception when the dump
  // holds a secondary one (for example from Crash Logger's memory probes).
  std::wstring crash_logger_exception_type;      // "EXCEPTION_BREAKPOINT"
  std::wstring crash_logger_exception_location;  // "ucrtbase.dll+00C2B24"
  std::wstring crash_logger_exception_instruction;
  std::uint64_t crash_logger_exception_address = 0;
  // Relevant objects with a name or FormID but no plugin (spawned at runtime);
  // esp_name is empty.
  std::vector<CrashLoggerModReference> crash_logger_unattributed_objects;
  // ADR-0010: objects read from the crash dump itself (crashes only).
  std::vector<DumpObject> dump_objects;
  // Freezes and manual captures: the same per thread, threads with objects only.
  std::vector<FreezeThreadObjects> freeze_thread_objects;
  MemorySnapshot memory;
  GpuDriverLog gpu_driver_log;
  std::optional<DisplayChangeLog> display_changes;
  std::vector<ProblematicModule> problematic_modules;

  // Heuristic: suspects inferred from stack/module scanning
  std::vector<SuspectItem> suspects;
  // Raw stack addresses retained for the evidence section, outside the mod
  // ranking, when a complete game-only walk starts with a null call.
  std::vector<SuspectItem> null_jump_scan_context;
  bool suspects_from_stackwalk = false;
  std::optional<SignatureMatch> signature_match;
  std::unordered_map<std::uint64_t, std::string> resolved_functions;
  std::vector<ModuleStats> history_stats;
  BucketCorrelation history_correlation;
  std::vector<BucketCandidateRepeat> bucket_candidate_repeats;
  GraphicsEnvironment graphics_env;
  std::optional<GraphicsDiagResult> graphics_diag;
  bool has_plugin_scan = false;
  std::string plugin_scan_json_utf8;
  std::vector<std::wstring> missing_masters;
  bool needs_bees = false;
  std::vector<PluginRuleDiagnosis> plugin_diagnostics;
  // skse64.log of the captured session (environment context, never a cause candidate)
  SkseLogScanInfo skse_log;

  // Best-effort callstack (primary thread: crash thread, WCT cycle thread, or inferred main thread)
  std::uint32_t stackwalk_primary_tid = 0;
  // Two frames above the first plugin frame on (crash), or from frame 0
  // (freeze): what signatures and the evidence line read.
  std::vector<std::wstring> stackwalk_primary_frames;
  // What the report and the viewer show (FormatCrashCallstackForReport): a
  // crash stack from frame 0, the frames above the window put before it, so
  // it is longer than stackwalk_primary_frames when the window starts below
  // the top. Empty when not set; then stackwalk_primary_frames is shown
  // (ShownCallstackFrames).
  std::vector<std::wstring> stackwalk_display_frames;
  const std::vector<std::wstring>& ShownCallstackFrames() const
  {
    return stackwalk_display_frames.empty() ? stackwalk_primary_frames : stackwalk_display_frames;
  }
  std::vector<CrashBucketFrame> stackwalk_primary_bucket_frames;  // the ones the bucket key uses
  // ADR-0045: whether the shown thread's walk ended at the thread start, and
  // the module of every walked frame (empty when none), all of them, not the
  // shown window.
  bool stackwalk_reached_thread_start = false;
  std::vector<std::wstring> stackwalk_primary_modules;
  std::vector<std::uint64_t> stackwalk_primary_pcs;
  std::uint32_t stackwalk_total_frames = 0;
  std::uint32_t stackwalk_symbolized_frames = 0;
  std::uint32_t stackwalk_source_line_frames = 0;
  // ADR-0027: IDs in the Address Library the dump carries (0: none), which
  // label game frames "ID 29924+0x6bc".
  std::uint64_t address_library_ids = 0;
  // The shown thread's walk stopped before the thread start ("" when it did
  // not): "outside_modules", "non_code_address" or "no_unwind_info".
  std::string stackwalk_truncation;
  std::uint32_t stackwalk_truncation_depth = 0;     // frames walked before the cut
  std::uint64_t stackwalk_truncation_address = 0;   // the rejected caller, or the last frame
  std::wstring stackwalk_truncation_module;         // no_unwind_info: the frame's module
  std::wstring stackwalk_truncation_unloaded_module;  // the cut address lies in this unloaded DLL
  // ADR-0027: the cut address lies in a mod's hook code the helper recorded
  // (this page, 0: not), and the next jump recorded in that code
  // ("SkyrimSE.exe+0x37f9e6 (ID 23329+0x776)", that many bytes after the
  // address; empty when none follows within kHookCodeNextJumpWindow).
  std::uint64_t stackwalk_truncation_hook_page = 0;
  std::wstring stackwalk_truncation_hook_next_jump;
  std::uint32_t stackwalk_truncation_hook_next_jump_distance = 0;
  // ADR-0050: the console command the shown thread was carrying out. The frame
  // is the one of its function, or of the game's call of that function, counted
  // from the crash; unset: no command. The name is empty for a mod's command and
  // when the game's file is not here to look it up in.
  std::optional<std::size_t> console_command_frame;
  ConsoleCommandInfo console_command;
  std::wstring console_command_module;  // the mod the game called for it; empty: the game's own, or not known
  // The plugins on that stack only below that frame: they hooked the console or
  // ran the command. Left out of the suspects.
  std::vector<std::wstring> console_command_passers;
  std::wstring fault_unloaded_module;  // the exception address lies in this unloaded DLL
  // ADR-0019: what the faulting instruction of an access violation did
  // (verdict empty: nothing to say).
  FaultInstructionInfo fault_instruction;
  // ADR-0039: the exception the crashing thread was handling when this one
  // happened, from its stack (detected false: none).
  EarlierExceptionInfo earlier_exception;
  HookStubRaceInfo hook_stub_race;
  // ADR-0024: whose hook the freed code a bad_jump went to was, from the
  // helper's record of hook stubs while the game ran.
  FreedHookInfo freed_hook;
  std::wstring symbol_search_path;  // effective DbgHelp search path (best-effort)
  std::wstring symbol_cache_path;   // inferred/selected local cache path (best-effort)
  std::wstring dbghelp_path;        // effective dbghelp runtime path (best-effort)
  std::wstring dbghelp_version;     // dbghelp file version (best-effort)
  std::wstring msdia_path;          // effective msdia140 runtime path (best-effort)
  bool msdia_available = false;
  bool symbol_cache_ready = false;
  bool symbol_runtime_degraded = false;
  bool incident_capture_profile_present = false;
  std::optional<IncidentSnapshot> incident_snapshot;
  std::string incident_capture_kind;               // crash / hang / manual / crash_recapture
  bool incident_unhandled_exception_signal = false;
  // ADR-0055: the game stood still inside a handler of this exception when the
  // dump was written.
  bool incident_stopped_in_handler = false;
  std::optional<bool> incident_process_exited_during_dump;
  std::optional<IncidentSecondFault> incident_second_fault;
  // ADR-0036 addendum: B has its own dump and ended the game, so this dump's
  // exception is an earlier one; the quick answer, the conclusion and the
  // first recommendation point to B's dump (EvidenceBuilder.cpp).
  bool second_fault_lead = false;
  // ADR-0055: that stop is how the game ended, as far as the records say: the
  // player saw a freeze. The quick answer stays a crash's, whose exception it is.
  bool is_freeze_in_handler = false;
  // The last recommendation is the second-fault note, which the next action skips.
  bool second_fault_note_last = false;
  std::string incident_capture_profile_base_mode;  // mini / default / full
  bool incident_capture_profile_code_segments = false;
  bool incident_capture_profile_process_thread_data = false;
  bool incident_capture_profile_full_memory_info = false;
  bool incident_capture_profile_module_headers = false;
  bool incident_capture_profile_indirect_memory = false;
  bool incident_capture_profile_ignore_inaccessible_memory = false;
  bool incident_capture_profile_full_memory = false;
  bool incident_recapture_evaluation_present = false;
  bool incident_recapture_triggered = false;
  std::string incident_recapture_kind;            // crash / freeze
  std::string incident_recapture_target_profile;  // none / crash_richer / crash_full / freeze_snapshot_richer
  std::uint32_t incident_recapture_escalation_level = 0;
  std::vector<std::string> incident_recapture_reasons;
  bool online_symbol_source_allowed = false;
  bool online_symbol_source_used = false;
  bool path_redaction_applied = true;

  bool has_blackbox = false;
  bool is_second_fault_capture = false;
  std::uint64_t second_fault_qpc = 0;
  std::optional<double> second_fault_time_ms;  // On the blackbox clock.
  std::vector<EventRow> events;
  // Last SKSE UI task on the event clock (-1 = unknown). On AE this
  // can be a worker, so it need not be the last main-thread activity.
  double blackbox_last_heartbeat_ms = -1.0;
  std::string freeze_episode_key;
  FreezeRecurrence freeze_recurrence;
  bool freeze_history_pending = false;
  // The initialized counter has not moved since the plugin started.
  bool blackbox_heartbeat_not_started = false;

  // Optional: recent resource loads (best-effort; nif/hkx/tri)
  std::vector<ResourceRow> resources;
  std::vector<ResourceRow> recent_scripts;
  // Where the MO2 providers in `resources` come from: "crash_time" (profile
  // and mod list captured while the game ran), "analysis_time" (read from disk
  // at analysis, may not match the crash), or empty (no MO2 index).
  std::string mo2_providers_source;
  std::wstring mo2_profile_name;

  // Cross-signal actionable candidates (best-effort; mainly for EXE/system victim-like crashes)
  std::vector<ActionableCandidate> actionable_candidates;
  BlackboxFreezeSummary blackbox_freeze_summary;
  FirstChanceSummary first_chance_summary;
  HangThreadModuleConsensus hang_thread_module_consensus;
  ModalDialogWaitInfo modal_dialog_wait;
  MainThreadWaitInfo main_thread_wait;
  MainThreadLockOwnerInfo main_thread_lock_owner;
  WaitCycleInfo wait_cycle;
  CrashLoggerThreadDumpDeadlockInfo crash_logger_thread_dump_deadlock;
  EngineSpinInfo engine_spin;
  // ADR-0021: game threads waiting in a delay under game code, with the held
  // engine locks they point at, and the deadlock among them when there is one.
  std::vector<GameLockWaitThread> game_lock_waits;
  EngineLockDeadlockInfo engine_lock_deadlock;
  // The suspects came from the game main thread's stack (a freeze's stack walk
  // picks a deadlocked thread instead when there is one). A bystander wait only
  // speaks for the main thread's own stack.
  bool suspects_from_main_thread = false;
  FreezeAnalysisResult freeze_analysis;

  bool has_wct = false;
  std::string wct_json_utf8;

  std::string target_status;  // skyrim / other / unknown (incomplete module list)
  std::wstring target_image;  // filename only
  bool is_crash_like = false;
  bool is_hang_like = false;
  bool is_snapshot_like = false;
  bool is_manual_capture = false;

  std::wstring summary_sentence;
  // The summary in everyday words for players (QuickAnswer.h).
  QuickAnswer quick_answer;
  std::vector<EvidenceItem> evidence;
  std::vector<std::wstring> recommendations;
  std::vector<std::wstring> troubleshooting_steps;
  std::wstring troubleshooting_title;

  // Diagnostic messages from best-effort subsystems (data loading, CrashLogger integration, etc.)
  std::vector<std::wstring> diagnostics;
};

// The dump holds a C++ exception (0xE06D7363) that Crash Logger also logged as
// its unhandled exception: a real crash, not a caught throw. With the default
// CrashHookMode=1 the plugin records a C++ exception only in that case.
// C++ throws can share an exception location, so require an unambiguous pairing.
inline bool IsCrashLoggerConfirmedCppException(const AnalysisResult& r)
{
  if (r.exc_code != 0xE06D7363u || r.crash_logger_pairing_ambiguous) {
    return false;
  }
  std::wstring type = r.crash_logger_exception_type;
  for (auto& ch : type) {
    ch = static_cast<wchar_t>(ch >= L'A' && ch <= L'Z' ? ch + (L'a' - L'A') : ch);
  }
  return type.find(L"c++ exception") != std::wstring::npos;
}

struct AnalyzeOptions
{
  bool debug = false;
  bool allow_online_symbols = false;
  bool redact_paths = true;
  std::wstring data_dir;  // Optional analyzer data directory (e.g. "<exe>/data")
  std::string game_version;  // Optional override (e.g. "1.6.640.0")
  std::wstring output_dir;   // Optional output base directory for crash history
  bool use_crash_logger = true;  // false: do not pair a Crash Logger log (CLI --no-crash-logger)
  i18n::Language language = i18n::DefaultLanguage();
};

bool AnalyzeDump(const std::wstring& dumpPath, const std::wstring& outDir, const AnalyzeOptions& opt, AnalysisResult& out, std::wstring* err);

}  // namespace skydiag::dump_tool
