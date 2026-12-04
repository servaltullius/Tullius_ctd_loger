#include "DisplayChangeWatcher.h"

#include <Windows.h>
#include <process.h>

#include <atomic>
#include <mutex>
#include <optional>
#include <utility>

#include <nlohmann/json.hpp>

#include "SkyrimDiagHandle.h"

namespace skydiag::helper::internal {

DisplayModes ReadDesktopDisplayModes()
{
  DisplayModes modes;
  for (DWORD index = 0; ; ++index) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) {
      return modes;
    }
    if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0 ||
        (device.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0) {
      continue;
    }

    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (modes.size() == kMaxDisplaysPerSample ||
        !EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0) ||
        mode.dmPelsWidth == 0 || mode.dmPelsHeight == 0) {
      return {};
    }
    modes.push_back({ mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency,
                      (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0 });
  }
}

struct DisplayChangeWatcher::State
{
  Sampler sampler;
  DWORD intervalMs = 0;
  skydiag::UniqueHandle stopEvent;
  std::atomic<bool> failed = false;
  std::mutex mutex;
  DisplayChangeHistory history;

  static unsigned __stdcall Run(void* context) noexcept
  {
    const std::unique_ptr<std::shared_ptr<State>> owner(static_cast<std::shared_ptr<State>*>(context));
    auto& state = **owner;
    try {
      LARGE_INTEGER frequency{};
      QueryPerformanceFrequency(&frequency);
      if (frequency.QuadPart > 0 && WaitForSingleObject(state.stopEvent.get(), 0) == WAIT_TIMEOUT) {
        const auto now = [&frequency] {
          LARGE_INTEGER qpc{};
          QueryPerformanceCounter(&qpc);
          return static_cast<double>(qpc.QuadPart) / static_cast<double>(frequency.QuadPart);
        };
        do {
          const double startSec = now();
          auto modes = state.sampler();
          const double endSec = now();
          if (WaitForSingleObject(state.stopEvent.get(), 0) != WAIT_TIMEOUT) {
            break;
          }
          const std::lock_guard lock(state.mutex);
          state.history.Observe(startSec, endSec, std::move(modes));
        } while (WaitForSingleObject(state.stopEvent.get(), state.intervalMs) == WAIT_TIMEOUT);
      }
    } catch (...) {
      state.failed.store(true);
    }
    return 0;
  }
};

DisplayChangeWatcher::~DisplayChangeWatcher()
{
  Stop();
}

void DisplayChangeWatcher::Start() noexcept
{
  try {
    Start(ReadDesktopDisplayModes, std::chrono::seconds(1));
  } catch (...) {
    // A sampler allocation failure leaves capture available.
  }
}

void DisplayChangeWatcher::Start(Sampler sampler, std::chrono::milliseconds interval) noexcept
{
  Stop();
  try {
    auto state = std::make_shared<State>();
    state->sampler = std::move(sampler);
    state->intervalMs = static_cast<DWORD>(interval.count());
    state->stopEvent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!state->stopEvent) {
      return;
    }
    auto* context = new std::shared_ptr<State>(state);
    const auto thread = _beginthreadex(nullptr, 0, State::Run, context, 0, nullptr);
    if (!thread) {
      delete context;
      return;
    }
    CloseHandle(reinterpret_cast<HANDLE>(thread));
    state_ = std::move(state);
  } catch (...) {
    // This telemetry is optional even when the worker cannot be started.
  }
}

void DisplayChangeWatcher::Stop() noexcept
{
  if (state_) {
    SetEvent(state_->stopEvent.get());
    state_.reset();
  }
}

nlohmann::json DisplayChangeWatcher::TryCaptureJson(double heartbeatQpcSec) const noexcept
{
  if (!state_) {
    return nullptr;
  }
  try {
    const auto snapshot = [&]() -> std::optional<DisplayChangeHistory> {
      const std::unique_lock lock(state_->mutex, std::try_to_lock);
      if (!lock.owns_lock() || state_->failed.load() || state_->history.lastModes.empty()) {
        return std::nullopt;
      }
      return state_->history;
    }();
    if (!snapshot) {
      return nullptr;
    }

    const auto modesJson = [](const DisplayModes& modes) {
      auto rows = nlohmann::json::array();
      for (const auto& mode : modes) {
        rows.push_back({ { "width", mode.width }, { "height", mode.height }, { "hz", mode.hz }, { "primary", mode.primary } });
      }
      return rows;
    };
    auto changes = nlohmann::json::array();
    for (const auto& change : snapshot->changes) {
      changes.push_back({
        { "afterSec", change.afterSec - heartbeatQpcSec },
        { "bySec", change.bySec - heartbeatQpcSec },
        { "before", modesJson(change.before) },
        { "after", modesJson(change.after) },
      });
    }
    return {
      { "sampledSinceSec", snapshot->sampledSinceSec - heartbeatQpcSec },
      { "lastSampleSec", snapshot->lastSampleSec - heartbeatQpcSec },
      { "total", snapshot->total },
      { "changes", std::move(changes) },
    };
  } catch (...) {
    return nullptr;
  }
}

DisplayChangeWatcher& DisplayChanges()
{
  static DisplayChangeWatcher watcher;
  return watcher;
}

}  // namespace skydiag::helper::internal
