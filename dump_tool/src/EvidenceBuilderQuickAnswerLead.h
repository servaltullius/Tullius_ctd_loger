#pragma once

#include "I18nCore.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace skydiag::dump_tool {

struct AnalysisResult;

namespace internal {

struct EvidenceBuildContext;

namespace quick_answer {

// What the answer names.
enum class LeadType : std::uint8_t {
  kNone,
  kMod,            // a DLL or plugin of a mod
  kProgram,        // software outside the game and its mods
  kCrashLogger,    // Crash Logger's own thread dump
  kGpuDriver,      // the graphics driver side
};

// Why the lead is not certain (the why_not_certain line).
enum class Doubt : std::uint8_t {
  kNone,
  kInsideMod,        // the game crashed inside this mod
  kNullCaller,       // this mod's decoded call went to a null function pointer
  kNullFrame,        // this mod's frame was right under a null jump (call or tail jump)
  kOtherFile,        // it crashed elsewhere; clues point here
  kConflict,         // the clues are split between two mods
  kNearbyOnly,       // only seen near the crash or freeze in memory
  kPluginData,       // the game was handling this plugin's data
  kSharedMod,        // a hook framework many mods run through
  kFreezeRunning,         // this mod's code was on the stuck thread
  kMainThreadWaiter,
  kFreezeActivelyRunning, // running across WCT passes, as was another thread of its job pool
  kDeadlock,              // threads waiting on each other
  kProgram,          // the crash was inside external software
  kGpu,              // the game waited on the graphics driver
  kGpuRunning,       // the game was running the graphics driver's code
  kCrashLogger,      // the thread dump deadlock is inferred
  kKnownIssue,       // matches a known problem
  kModalCaller,      // the dialog's opener
  kModalNamed,       // the DLL the dialog names (its opener was not seen)
  kEarlierException, // ADR-0039: it failed first; the crash came while handling it
  kHandlingEarlier,  // ADR-0039: it crashed handling another file's earlier error
};

struct Lead
{
  LeadType type = LeadType::kNone;
  std::string case_id = "none";
  std::wstring name;  // mod name, program name or readable file name
  std::wstring file;  // file name only
  bool is_plugin_file = false;      // .esp/.esm/.esl
  bool is_hook_framework = false;   // update rather than disable
  bool is_actively_running = false; // Running+advancing across WCT passes with a running pool peer
  i18n::ConfidenceLevel level = i18n::ConfidenceLevel::kUnknown;
  Doubt doubt = Doubt::kNone;
  std::wstring conflict_name;  // the other mod, for Doubt::kConflict and kDeadlock
};

std::wstring BaseName(std::wstring_view path);
Lead ModLead(const AnalysisResult& r, std::wstring_view file, std::wstring_view modName, i18n::ConfidenceLevel level);
bool IsModModule(const AnalysisResult& r, std::wstring_view file);
Lead CrashLead(const AnalysisResult& r, const EvidenceBuildContext& ctx);
Lead FreezeLead(const AnalysisResult& r, const EvidenceBuildContext& ctx);

}  // namespace quick_answer
}  // namespace internal
}  // namespace skydiag::dump_tool
