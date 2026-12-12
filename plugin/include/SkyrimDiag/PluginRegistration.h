#pragma once

#include <atomic>
#include <cstdint>

namespace skydiag::plugin {

// The listener is optional for crash capture. It supplies kDataLoaded and
// game lifecycle messages, so distinguish the two ways it can be absent.
enum class MessagingStatus : std::uint8_t { Registered, NoInterface, Rejected };

template<class Messaging, class Callback>
MessagingStatus RegisterMessaging(Messaging* messaging, Callback listener)
{
  if (!messaging) return MessagingStatus::NoInterface;
  return messaging->RegisterListener(listener) ? MessagingStatus::Registered : MessagingStatus::Rejected;
}

// kDataLoaded is a process-wide activation. A second notification must not
// attach a duplicate event sink or create another scheduler.
class DataLoadedGate
{
public:
  bool Enter() noexcept { return !started_.exchange(true, std::memory_order_relaxed); }
private:
  std::atomic_bool started_{false};
};

}  // namespace skydiag::plugin
