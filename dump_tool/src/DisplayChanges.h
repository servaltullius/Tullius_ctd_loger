#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace skydiag::dump_tool {

// ADR-0042: a change this soon before the game's last response (its last
// heartbeat) is worth naming beside a freeze.
inline constexpr double kDisplayChangeNearFreezeSec = 30.0;
// The helper looks once a second, so the newest sample can be a little older
// than the last heartbeat of a game that runs normally.
inline constexpr double kDisplaySampleSlackSec = 2.0;

struct DisplayModeRow
{
  std::uint32_t width;
  std::uint32_t height;
  std::uint32_t hz;
  bool primary;
};

// Seconds from the last heartbeat (negative: before it). The change came after
// `afterSec` and by `bySec`.
struct DisplayChangeRow
{
  double afterSec;
  double bySec;
  std::vector<DisplayModeRow> before;
  std::vector<DisplayModeRow> after;
};

struct DisplayChangeLog
{
  // The samples up to lastSampleSec have no gap since sampledSinceSec.
  double sampledSinceSec = 0.0;
  double lastSampleSec = 0.0;
  std::uint64_t total = 0;
  std::vector<DisplayChangeRow> changes;

  bool CoversLastHeartbeat() const { return sampledSinceSec <= 0.0 && lastSampleSec >= -kDisplaySampleSlackSec; }
};

// The WCT JSON's capture.displayChanges; none when it is absent or malformed.
std::optional<DisplayChangeLog> TryParseDisplayChanges(std::string_view wctJson) noexcept;
// The last change before, or around, the game's last response; null without
// one. A later change did not freeze the game (e.g. a remote connection made to
// look at it).
const DisplayChangeRow* LastDisplayChangeBeforeResponse(const DisplayChangeLog& log);
// The change to report: that one, else the first later one; null without any.
const DisplayChangeRow* ReportedDisplayChange(const DisplayChangeLog& log);
// "3840x2160 120 Hz → 2560x1440 60 Hz, 게임의 마지막 응답 약 9초 전"
std::wstring DescribeDisplayChange(const DisplayChangeRow& change, bool en);
std::wstring DescribeDisplayChanges(const DisplayChangeLog& log, bool en);

}  // namespace skydiag::dump_tool
