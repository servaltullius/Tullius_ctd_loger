#pragma once

// ADR-0022: a request to close the game (Alt+F4, the window's X button, the
// game's own Quit) recorded in the blackbox (EventType::kCloseRequest), and
// the rule that makes a crash right after one a forced-close error, not a CTD.
// The plugin classifies the window messages, the helper and the analyzer
// apply the same rule to the blackbox.
//
// Deliberately free of <Windows.h>: the Linux unit tests use it too.

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace skydiag {

// EventType::kCloseRequest payload.a. Payload b is the window message (0 when
// none), c its wParam (the QuitFlagReason for the quit flag), d the
// CloseRequestSource.
enum class CloseRequestKind : std::uint8_t
{
  kNone = 0,
  // Alt+F4 on the game window (Alt and F4 held when the close came).
  kAltF4 = 1,
  // SC_CLOSE without Alt+F4: the X button, the window menu, the taskbar's
  // "Close window".
  kWindowClose = 2,
  // WM_CLOSE with no SC_CLOSE before it: another program (Task Manager's End
  // task) or the game itself asked the window to close.
  kCloseMessage = 3,
  // The game's quit flag (Main::quitGame) became set while a menu one quits
  // from was open or had just closed: Quit (to desktop) in its menus, or qqq
  // in the console.
  kGameQuit = 4,
  // The quit flag became set with no such menu and without Alt+F4 seen held:
  // a forced quit, most likely Alt+F4 (Skyrim reads the keyboard through
  // DirectInput and quits on Alt+F4 itself; no window message carries it).
  kForcedQuit = 5,
};

// Where the plugin saw it (payload d).
enum class CloseRequestSource : std::uint8_t
{
  kSentMessage = 0,    // WH_CALLWNDPROC
  kPostedMessage = 1,  // WH_GETMESSAGE
  kQuitFlag = 2,       // Main::quitGame became set (heartbeat task)
  kKeys = 3,           // Alt+F4 held with the game in front (25 ms key sampler)
  kKeysAtCrash = 4,    // Alt+F4 held with the game in front when the crash was recorded
};

constexpr bool IsCloseRequestKind(std::uint64_t value) noexcept
{
  return value >= static_cast<std::uint64_t>(CloseRequestKind::kAltF4) &&
         value <= static_cast<std::uint64_t>(CloseRequestKind::kForcedQuit);
}

// ADR-0035: a close request that means the game's quit flag was set (game_quit
// or forced_quit). The main loop ends then and the game does not come back, so
// a freeze after one is its shutdown. Alt+F4 seen by the keys, a window close
// and a close message are not: the game may not have quit on them.
constexpr bool IsQuitFlagCloseRequest(std::uint64_t value) noexcept
{
  return value == static_cast<std::uint64_t>(CloseRequestKind::kGameQuit) ||
         value == static_cast<std::uint64_t>(CloseRequestKind::kForcedQuit);
}

// Whether a recorded EventType::kCloseRequest event came from Main::quitGame
// becoming set (either via its quit-flag kinds or via payload.d == kQuitFlag,
// which also occurs when Alt+F4 was held as the quit flag became set).
constexpr bool IsQuitFlagCloseRequestEvent(std::uint64_t payloadA, std::uint64_t payloadD) noexcept
{
  return IsQuitFlagCloseRequest(payloadA) ||
         (payloadA == static_cast<std::uint64_t>(CloseRequestKind::kAltF4) &&
          payloadD == static_cast<std::uint64_t>(CloseRequestSource::kQuitFlag));
}

// A close observed after an already reportable stall cannot explain its onset.
// At the boundary there is no ordering evidence. Missing clocks fail closed.
constexpr bool CloseAfterHangThreshold(double secondsAfterHeartbeat, std::uint32_t thresholdSec) noexcept
{
  return thresholdSec != 0 && secondsAfterHeartbeat > static_cast<double>(thresholdSec);
}

// Summary JSON / report / helper log id.
constexpr const char* CloseRequestKindId(CloseRequestKind kind) noexcept
{
  switch (kind) {
    case CloseRequestKind::kAltF4:
      return "alt_f4";
    case CloseRequestKind::kWindowClose:
      return "window_close";
    case CloseRequestKind::kCloseMessage:
      return "close_message";
    case CloseRequestKind::kGameQuit:
      return "game_quit";
    case CloseRequestKind::kForcedQuit:
      return "forced_quit";
    default:
      return "";
  }
}

// Helper log wording: "Alt+F4", "the window was closed", ...
constexpr const wchar_t* CloseRequestKindLabel(CloseRequestKind kind) noexcept
{
  switch (kind) {
    case CloseRequestKind::kAltF4:
      return L"Alt+F4";
    case CloseRequestKind::kWindowClose:
      return L"window closed";
    case CloseRequestKind::kCloseMessage:
      return L"close request to the window";
    case CloseRequestKind::kGameQuit:
      return L"quit from the game's menu";
    case CloseRequestKind::kForcedQuit:
      return L"forced quit, probably Alt+F4";
    default:
      return L"";
  }
}

// The window messages the plugin looks at (Windows values).
inline constexpr std::uint32_t kWmClose = 0x0010u;
inline constexpr std::uint32_t kWmQuit = 0x0012u;
inline constexpr std::uint32_t kWmSysKeyDown = 0x0104u;
inline constexpr std::uint32_t kWmSysCommand = 0x0112u;
inline constexpr std::uint64_t kScClose = 0xF060u;
inline constexpr std::uint64_t kVkF4 = 0x73u;
// WM_SYSKEYDOWN lParam: bit 29 is the context code (Alt held), bit 30 the
// previous key state (set on auto-repeat).
inline constexpr std::uint64_t kKeyAltContextBit = 1ull << 29;
inline constexpr std::uint64_t kKeyRepeatBit = 1ull << 30;

// One Alt+F4 is a posted WM_SYSKEYDOWN, then SC_CLOSE (DefWindowProc posts
// it), then WM_CLOSE (DefWindowProc sends it for SC_CLOSE); a request of the
// same kind within this time is the same one, and an SC_CLOSE / WM_CLOSE this
// soon after Alt+F4 came from it.
inline constexpr std::uint64_t kCloseRequestRepeatMs = 1000;

// Plugin state for ObserveCloseRequestMessage; only the window's thread
// touches it.
struct CloseRequestTracker
{
  bool altF4KeySeen = false;
  std::uint64_t altF4KeyMs = 0;
  bool sysCloseSeen = false;
  std::uint64_t sysCloseMs = 0;
  bool recorded = false;
  CloseRequestKind recordedKind = CloseRequestKind::kNone;
  std::uint64_t recordedMs = 0;
};

constexpr bool IsWithinCloseRequestRepeat(bool seen, std::uint64_t thenMs, std::uint64_t nowMs) noexcept
{
  return seen && nowMs >= thenMs && nowMs - thenMs <= kCloseRequestRepeatMs;
}

// A message for the game window, posted (taken from the queue) or sent.
// altDown / f4Down: GetKeyState of Alt and F4, the input state of the
// message being handled. Returns the kind to record, or kNone (not a close,
// or the same close again).
//
// WM_SYSKEYDOWN F4 with Alt counts as Alt+F4 by itself, before any SC_CLOSE:
// a game that turns Alt+F4 into its own quit never lets DefWindowProc post
// one. If the game ignores the keys nothing closes, and only a crash within
// kForcedCloseCrashWindowMs after would be taken for a forced close.
constexpr CloseRequestKind ObserveCloseRequestMessage(
  CloseRequestTracker* tracker,
  std::uint32_t message,
  std::uint64_t wParam,
  std::uint64_t lParam,
  bool altDown,
  bool f4Down,
  std::uint64_t nowMs) noexcept
{
  if (!tracker) {
    return CloseRequestKind::kNone;
  }
  const bool afterAltF4 =
    (altDown && f4Down) || IsWithinCloseRequestRepeat(tracker->altF4KeySeen, tracker->altF4KeyMs, nowMs);
  CloseRequestKind kind = CloseRequestKind::kNone;
  if (message == kWmSysKeyDown) {
    // An auto-repeat of a held Alt+F4 is the same press.
    if ((wParam & 0xFFFFu) != kVkF4 || (lParam & kKeyRepeatBit) != 0u ||
        ((lParam & kKeyAltContextBit) == 0u && !altDown)) {
      return CloseRequestKind::kNone;
    }
    kind = CloseRequestKind::kAltF4;
    tracker->altF4KeySeen = true;
    tracker->altF4KeyMs = nowMs;
  } else if (message == kWmSysCommand) {
    // The low four bits of an SC_ command are the system's own.
    if ((wParam & 0xFFF0u) != kScClose) {
      return CloseRequestKind::kNone;
    }
    kind = afterAltF4 ? CloseRequestKind::kAltF4 : CloseRequestKind::kWindowClose;
    tracker->sysCloseSeen = true;
    tracker->sysCloseMs = nowMs;
  } else if (message == kWmQuit) {
    // The loop ends after any quit; alone it does not say which one (the
    // quit flag does, QuitFlagCloseRequestKind).
    if (!afterAltF4) {
      return CloseRequestKind::kNone;
    }
    kind = CloseRequestKind::kAltF4;
  } else if (message == kWmClose) {
    if (afterAltF4) {
      kind = CloseRequestKind::kAltF4;
    } else if (IsWithinCloseRequestRepeat(tracker->sysCloseSeen, tracker->sysCloseMs, nowMs)) {
      kind = CloseRequestKind::kWindowClose;
    } else {
      kind = CloseRequestKind::kCloseMessage;
    }
  } else {
    return CloseRequestKind::kNone;
  }
  if (tracker->recorded && tracker->recordedKind == kind &&
      IsWithinCloseRequestRepeat(true, tracker->recordedMs, nowMs)) {
    return CloseRequestKind::kNone;
  }
  tracker->recorded = true;
  tracker->recordedKind = kind;
  tracker->recordedMs = nowMs;
  return kind;
}

// Skyrim takes Alt+F4 through DirectInput and sets its quit flag itself, so
// the change of Main::quitGame is the signal every quit gives; what it was is
// decided when it is seen:
//   - Alt and F4 held then, or seen held (GetAsyncKeyState, which DirectInput
//     does not hide) within kQuitFlagAltF4RecentMs: Alt+F4;
//   - else a menu open as one quits (the confirmation MessageBoxMenu, Main
//     Menu, Console, the Journal's System page) still open, or the confirmation closed within
//     kQuitFlagMenuRecentMs (the game closes it as it quits): Quit from the
//     menu. Any other menu just closed does not count: a console closed
//     before an Alt+F4 the sampler missed would read as Quit;
//   - else a forced quit, most likely Alt+F4 the plugin did not see held.
inline constexpr std::uint64_t kQuitFlagAltF4RecentMs = 1500;
inline constexpr std::uint64_t kQuitFlagMenuRecentMs = 3000;

enum class QuitFlagReason : std::uint8_t
{
  kAltF4Held,
  kMenuOpen,
  kMenuClosed,
  kNoMenuNoKeys,
};

struct QuitFlagDecision
{
  CloseRequestKind kind = CloseRequestKind::kForcedQuit;
  QuitFlagReason reason = QuitFlagReason::kNoMenuNoKeys;
};

constexpr bool IsRecentTimestamp(std::uint64_t then, std::uint64_t now, std::uint64_t window) noexcept
{
  return then != 0u && now >= then && now - then <= window;
}

// altF4HeldNow: both keys down when the flag was seen. altF4SeenMs /
// quitMenuClosedMs: GetTickCount64 of the last time (0: never).
constexpr QuitFlagDecision QuitFlagCloseRequestKind(
  bool altF4HeldNow,
  std::uint64_t altF4SeenMs,
  bool quitMenuOpen,
  std::uint64_t quitMenuClosedMs,
  std::uint64_t nowMs) noexcept
{
  if (altF4HeldNow || IsRecentTimestamp(altF4SeenMs, nowMs, kQuitFlagAltF4RecentMs)) {
    return { CloseRequestKind::kAltF4, QuitFlagReason::kAltF4Held };
  }
  if (quitMenuOpen) {
    return { CloseRequestKind::kGameQuit, QuitFlagReason::kMenuOpen };
  }
  if (IsRecentTimestamp(quitMenuClosedMs, nowMs, kQuitFlagMenuRecentMs)) {
    return { CloseRequestKind::kGameQuit, QuitFlagReason::kMenuClosed };
  }
  return { CloseRequestKind::kForcedQuit, QuitFlagReason::kNoMenuNoKeys };
}

// The 25 ms key sampler: true on the sample where Alt and F4 become held
// together while the game window is the foreground window (Alt+F4 in
// another program while the game runs behind it does not count). Holding
// the keys records one press; releasing and pressing again records another,
// subject to the shared repeat check below.
struct AltF4KeySampler
{
  bool held = false;
};

constexpr bool ObserveAltF4Keys(AltF4KeySampler* sampler, bool altDown, bool f4Down, bool gameForeground) noexcept
{
  if (!sampler) {
    return false;
  }
  const bool held = altDown && f4Down && gameForeground;
  const bool pressed = held && !sampler->held;
  sampler->held = held;
  return pressed;
}

// One Alt+F4 can be seen by the key sampler, a window hook, the crash
// handler and the quit flag; the first records it, and an Alt+F4 recorded
// within windowMs before is the same press (kCloseRequestRepeatMs for the
// sampler and the hooks, kQuitFlagAltF4RecentMs for the quit flag and the
// crash, which come later in the same press).
constexpr bool IsAltF4AlreadyRecorded(std::uint64_t recordedMs, std::uint64_t nowMs, std::uint64_t windowMs) noexcept
{
  return IsRecentTimestamp(recordedMs, nowMs, windowMs);
}

// A crash this soon after an Alt+F4 seen by the keys, a window close or a
// close message is part of the game closing: Skyrim stops its main loop and
// tears down (renderer, heaps, plugin DLLs), which takes a few seconds with a
// large load order. Ten seconds covers a slow teardown; a crash in play that
// soon after a close the game ignored is far less likely than one in the
// teardown.
inline constexpr std::uint64_t kForcedCloseCrashWindowMs = 10'000;

// Whether a close request of this kind, beforeMs before a crash, makes it a
// forced-close error. The quit flag's kinds (IsQuitFlagCloseRequest) have no
// time limit (ADR-0022, 2026-11-17): once the flag is set the main loop has
// ended and the game does not come back, so every later crash is in its
// shutdown, which under MO2's usvfs can take minutes. The others keep the
// window: the game may have ignored them and played on.
constexpr bool CloseRequestCoversCrash(CloseRequestKind kind, double beforeMs) noexcept
{
  if (!IsCloseRequestKind(static_cast<std::uint64_t>(kind)) || !(beforeMs >= 0.0)) {
    return false;
  }
  return IsQuitFlagCloseRequest(static_cast<std::uint64_t>(kind)) ||
         beforeMs <= static_cast<double>(kForcedCloseCrashWindowMs);
}

// The same for a CloseRequestKindId ("game_quit", ...): true when the kind has
// a time window (a known kind that is not the quit flag's), so the summary
// JSON's window_seconds applies to it.
constexpr bool CloseRequestKindIdHasWindow(std::string_view id) noexcept
{
  for (auto value = static_cast<std::uint64_t>(CloseRequestKind::kAltF4); IsCloseRequestKind(value); ++value) {
    if (id == CloseRequestKindId(static_cast<CloseRequestKind>(value))) {
      return !IsQuitFlagCloseRequest(value);
    }
  }
  return false;
}

struct ForcedCloseMatch
{
  CloseRequestKind kind = CloseRequestKind::kNone;
  // From the close request to the crash.
  double msBeforeCrash = 0.0;
  // True when the winning close request came from Main::quitGame becoming set
  // (no time window applies even when kind is kAltF4).
  bool fromQuitFlag = false;

  constexpr bool matched() const noexcept { return kind != CloseRequestKind::kNone; }
};

// Which request names the close when several came: the player's own key or
// click first, then the quit flag (menu, then forced), then a bare WM_CLOSE
// (which the game may send itself while quitting).
constexpr int CloseRequestRank(CloseRequestKind kind) noexcept
{
  switch (kind) {
    case CloseRequestKind::kAltF4:
      return 0;
    case CloseRequestKind::kWindowClose:
      return 1;
    case CloseRequestKind::kGameQuit:
      return 2;
    case CloseRequestKind::kForcedQuit:
      return 3;
    case CloseRequestKind::kCloseMessage:
      return 4;
    default:
      return 5;
  }
}

// Reads the blackbox oldest first (AddCloseRequest for kCloseRequest events,
// AddCrash for kCrash events, times on one clock in milliseconds) and finds a
// close request before the newest crash that covers it
// (CloseRequestCoversCrash: the quit flag at any time before it, the others
// at most kForcedCloseCrashWindowMs before it).
class ForcedCloseScanner
{
public:
  constexpr void AddCloseRequest(double timeMs, std::uint64_t payloadA, std::uint64_t payloadD = 0u) noexcept
  {
    if (!IsCloseRequestKind(payloadA)) {
      return;
    }
    // Kept apart: window messages the game sends itself while it shuts down
    // must not push out the quit flag, which has no time limit.
    const bool fromQuitFlag = IsQuitFlagCloseRequestEvent(payloadA, payloadD);
    Ring& ring = fromQuitFlag ? quitFlags_ : others_;
    ring.requests[ring.next] = Request{ static_cast<CloseRequestKind>(payloadA), timeMs, fromQuitFlag };
    ring.next = (ring.next + 1u) % kKeptRequests;
    if (ring.count < kKeptRequests) {
      ++ring.count;
    }
  }

  constexpr void AddCrash(double timeMs) noexcept
  {
    hasCrash_ = true;
    crashMs_ = timeMs;
  }

  constexpr ForcedCloseMatch Result() const noexcept
  {
    ForcedCloseMatch best{};
    if (!hasCrash_) {
      return best;
    }
    for (const Ring* ring : { &quitFlags_, &others_ }) {
      for (std::size_t i = 0; i < ring->count; ++i) {
        const Request& request = ring->requests[i];
        const double before = crashMs_ - request.timeMs;
        const bool covers = request.fromQuitFlag
          ? (IsCloseRequestKind(static_cast<std::uint64_t>(request.kind)) && before >= 0.0)
          : CloseRequestCoversCrash(request.kind, before);
        if (!covers) {
          continue;
        }
        const int rank = CloseRequestRank(request.kind);
        const int bestRank = CloseRequestRank(best.kind);
        // The nearer one of the same kind; prefer quit-flag provenance on a tie.
        if (rank < bestRank ||
            (rank == bestRank &&
             (before < best.msBeforeCrash ||
              (before == best.msBeforeCrash && request.fromQuitFlag && !best.fromQuitFlag)))) {
          best.kind = request.kind;
          best.msBeforeCrash = before;
          best.fromQuitFlag = request.fromQuitFlag;
        }
      }
    }
    return best;
  }

private:
  // Close requests are rare (one per close); the newest few of each are enough.
  static constexpr std::size_t kKeptRequests = 8;
  struct Request
  {
    CloseRequestKind kind = CloseRequestKind::kNone;
    double timeMs = 0.0;
    bool fromQuitFlag = false;
  };
  struct Ring
  {
    Request requests[kKeptRequests]{};
    std::size_t count = 0;
    std::size_t next = 0;
  };
  Ring quitFlags_{};
  Ring others_{};
  bool hasCrash_ = false;
  double crashMs_ = 0.0;
};

}  // namespace skydiag
