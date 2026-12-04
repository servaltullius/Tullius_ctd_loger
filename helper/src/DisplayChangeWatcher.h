#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include <nlohmann/json_fwd.hpp>

#include "DisplayChangeHistory.h"

namespace skydiag::helper::internal {

DisplayModes ReadDesktopDisplayModes();

// ADR-0042: looks at Windows' display settings once a second while the game
// runs. On a thread of its own, since the calls can block while the GPU hangs,
// which is when the helper has a freeze to capture. Stop never waits for it: the
// thread co-owns the state and touches nothing else. The helper loop's thread
// calls all of these.
class DisplayChangeWatcher
{
public:
  DisplayChangeWatcher() = default;
  ~DisplayChangeWatcher();
  DisplayChangeWatcher(const DisplayChangeWatcher&) = delete;
  DisplayChangeWatcher& operator=(const DisplayChangeWatcher&) = delete;

  using Sampler = std::function<DisplayModes()>;
  void Start() noexcept;
  void Start(Sampler sampler, std::chrono::milliseconds interval) noexcept;
  void Stop() noexcept;
  nlohmann::json TryCaptureJson(double heartbeatQpcSec) const noexcept;

private:
  struct State;
  std::shared_ptr<State> state_;
};

DisplayChangeWatcher& DisplayChanges();

}  // namespace skydiag::helper::internal
