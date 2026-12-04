#include "DisplayChanges.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "EvidenceBuilderPrivate.h"

namespace skydiag::dump_tool {
namespace {

constexpr std::uint64_t kDisplayChangesKept = 32;
constexpr std::size_t kMaxDisplaysPerSample = 64;
constexpr double kMaxSampleDistanceSec = static_cast<double>((std::numeric_limits<std::int32_t>::max)());

std::uint64_t ReadUnsigned(const nlohmann::json& value, std::uint64_t min, std::uint64_t max)
{
  if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<std::int64_t>() < 0)) {
    throw std::invalid_argument("expected a nonnegative integer");
  }
  const auto number = value.get<std::uint64_t>();
  if (number < min || number > max) {
    throw std::out_of_range("integer outside the display record's range");
  }
  return number;
}

double ReadSeconds(const nlohmann::json& value)
{
  if (!value.is_number()) {
    throw std::invalid_argument("expected a display sample time");
  }
  const double seconds = value.get<double>();
  if (!std::isfinite(seconds) || std::abs(seconds) > kMaxSampleDistanceSec) {
    throw std::out_of_range("invalid display sample time");
  }
  return seconds;
}

std::vector<DisplayModeRow> ReadModes(const nlohmann::json& rows)
{
  if (!rows.is_array() || rows.empty() || rows.size() > kMaxDisplaysPerSample) {
    throw std::invalid_argument("invalid display list");
  }
  std::vector<DisplayModeRow> modes;
  modes.reserve(rows.size());
  constexpr auto max = (std::numeric_limits<std::uint32_t>::max)();
  for (const auto& mode : rows) {
    modes.push_back({
      static_cast<std::uint32_t>(ReadUnsigned(mode.at("width"), 1, max)),
      static_cast<std::uint32_t>(ReadUnsigned(mode.at("height"), 1, max)),
      static_cast<std::uint32_t>(ReadUnsigned(mode.at("hz"), 0, max)),
      mode.at("primary").get<bool>(),
    });
  }
  return modes;
}

std::wstring DescribeModes(const std::vector<DisplayModeRow>& modes, bool en)
{
  std::vector<std::wstring> rows;
  for (const auto& mode : modes) {
    auto row = std::to_wstring(mode.width) + L"x" + std::to_wstring(mode.height);
    if (mode.hz > 1) {
      row += L" " + std::to_wstring(mode.hz) + L" Hz";
    }
    if (mode.primary && modes.size() > 1) {
      row += en ? L" (primary)" : L"(주 화면)";
    }
    rows.push_back(std::move(row));
  }
  return internal::JoinList(rows, rows.size(), L" + ");
}

std::wstring DescribeTime(const DisplayChangeRow& change, bool en)
{
  if (change.afterSec <= 0.0 && change.bySec >= 0.0) {
    return en ? L"around the game's last response (before or after it)" : L"게임의 마지막 응답 무렵(앞뒤는 알 수 없음)";
  }
  const bool before = change.bySec < 0.0;
  const double nearer = before ? -change.bySec : change.afterSec;
  const double farther = before ? -change.afterSec : change.bySec;
  // The change lies between two samples, normally a second apart. They are
  // further apart when a read failed or took long.
  std::wstring seconds;
  if (farther - nearer <= kDisplaySampleSlackSec) {
    const auto about = std::to_wstring((std::max)(1L, std::lround((nearer + farther) / 2.0)));
    seconds = en ? L"about " + about : L"약 " + about;
  } else {
    seconds = std::to_wstring(static_cast<long>(std::floor(nearer))) + (en ? L"-" : L"~") +
      std::to_wstring(static_cast<long>(std::ceil(farther)));
  }
  return en ? seconds + (before ? L" s before the game's last response" : L" s after the game's last response")
            : L"게임의 마지막 응답 " + seconds + (before ? L"초 전" : L"초 뒤");
}

}  // namespace

std::optional<DisplayChangeLog> TryParseDisplayChanges(std::string_view wctJson) noexcept
{
  try {
    const auto wct = nlohmann::json::parse(wctJson, nullptr, /*allow_exceptions=*/false);
    const auto capture = wct.find("capture");
    if (capture == wct.end()) {
      return std::nullopt;
    }
    const auto displayChanges = capture->find("displayChanges");
    if (displayChanges == capture->end()) {
      return std::nullopt;
    }
    const auto& record = *displayChanges;
    DisplayChangeLog log{};
    log.sampledSinceSec = ReadSeconds(record.at("sampledSinceSec"));
    log.lastSampleSec = ReadSeconds(record.at("lastSampleSec"));
    log.total = ReadUnsigned(record.at("total"), 0, (std::numeric_limits<std::uint64_t>::max)());
    const auto& changes = record.at("changes");
    if (log.sampledSinceSec > log.lastSampleSec || !changes.is_array() ||
        changes.size() != std::min(log.total, kDisplayChangesKept)) {
      return std::nullopt;
    }
    log.changes.reserve(changes.size());
    double previousAfter = -kMaxSampleDistanceSec;
    for (const auto& change : changes) {
      const auto after = ReadSeconds(change.at("afterSec"));
      const auto by = ReadSeconds(change.at("bySec"));
      if (after < previousAfter || by < after) {
        return std::nullopt;
      }
      log.changes.push_back({ after, by, ReadModes(change.at("before")), ReadModes(change.at("after")) });
      previousAfter = after;
    }
    return log;
  } catch (...) {
    return std::nullopt;
  }
}

const DisplayChangeRow* LastDisplayChangeBeforeResponse(const DisplayChangeLog& log)
{
  const auto it = std::find_if(log.changes.rbegin(), log.changes.rend(), [](const DisplayChangeRow& change) {
    return change.afterSec <= 0.0;
  });
  return it == log.changes.rend() ? nullptr : &*it;
}

const DisplayChangeRow* ReportedDisplayChange(const DisplayChangeLog& log)
{
  if (const auto* before = LastDisplayChangeBeforeResponse(log)) {
    return before;
  }
  return log.changes.empty() ? nullptr : &log.changes.front();
}

std::wstring DescribeDisplayChange(const DisplayChangeRow& change, bool en)
{
  return DescribeModes(change.before, en) + L" → " + DescribeModes(change.after, en) +
         L", " + DescribeTime(change, en);
}

std::wstring DescribeDisplayChanges(const DisplayChangeLog& log, bool en)
{
  if (const auto* change = ReportedDisplayChange(log)) {
    auto text = en ? std::to_wstring(log.total) + L" while the game ran" : L"게임 중 " + std::to_wstring(log.total) + L"번";
    if (log.total > 1) {
      const bool before = change->afterSec <= 0.0;
      text += en ? (before ? L", the last before the game's last response" : L", the first")
                 : (before ? L", 마지막 응답 전의 마지막 변경" : L", 첫 변경");
    }
    return text + L": " + DescribeDisplayChange(*change, en);
  }
  if (log.CoversLastHeartbeat()) {
    return en ? L"none while the game ran" : L"게임 중 없음";
  }
  return en ? L"unknown (the record does not reach the game's last response)"
            : L"확인하지 못함(화면 기록이 게임의 마지막 응답까지 이어지지 않음)";
}

}  // namespace skydiag::dump_tool
