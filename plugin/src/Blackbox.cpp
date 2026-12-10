#include "SkyrimDiag/Blackbox.h"

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <string_view>

#include "SkyrimDiagHash.h"
#include "SkyrimDiag/SharedMemory.h"
#include "SkyrimDiag/PerformanceCounter.h"

namespace skydiag::plugin {
namespace {

void PushEventImpl(
  skydiag::EventType type,
  const skydiag::EventPayload& payload,
  std::uint16_t usedBytes,
  bool bypassFrozen) noexcept
{
  auto* shm = GetShared();
  if (!shm) {
    return;
  }

  if (!bypassFrozen && (shm->header.state_flags & skydiag::kState_Frozen) != 0u) {
    return;
  }

  if (usedBytes > sizeof(skydiag::EventPayload)) {
    usedBytes = sizeof(skydiag::EventPayload);
  }

  const auto idx = static_cast<std::uint32_t>(
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shm->header.write_index)) - 1);

  auto& e = shm->events[idx % shm->header.capacity];
  const std::uint32_t seq = idx * 2u;

  e.seq = seq | 1u;  // odd => writing
  e.tid = GetCurrentThreadId();
  e.qpc = QpcNow();
  e.type = static_cast<std::uint16_t>(type);
  e.size = usedBytes;
  e.payload = payload;
  e.seq = seq;  // even => committed
}

}  // namespace

void PackShortText(std::string_view text, skydiag::EventPayload& payload, bool isUtf8) noexcept
{
  static_assert(sizeof(payload.b) + sizeof(payload.c) + sizeof(payload.d) == 24);
  char* dst = reinterpret_cast<char*>(&payload.b);
  std::memset(dst, 0, sizeof(payload.b) + sizeof(payload.c) + sizeof(payload.d));
  if (text.empty()) {
    return;
  }

  const std::size_t maxBytes = (sizeof(payload.b) + sizeof(payload.c) + sizeof(payload.d)) - 1;
  std::size_t copyLen = std::min<std::size_t>(text.size(), maxBytes);
  if (isUtf8 && copyLen < text.size()) {
    // If the first omitted byte is a UTF-8 continuation, omit its whole character.
    while (copyLen > 0 && (static_cast<unsigned char>(text[copyLen]) & 0xC0u) == 0x80u) {
      --copyLen;
    }
  }
  std::memcpy(dst, text.data(), copyLen);
  dst[copyLen] = '\0';
}

void PushEvent(skydiag::EventType type, const skydiag::EventPayload& payload, std::uint16_t usedBytes) noexcept
{
  PushEventImpl(type, payload, usedBytes, /*bypassFrozen=*/false);
}

void PushEventAlways(skydiag::EventType type, const skydiag::EventPayload& payload, std::uint16_t usedBytes) noexcept
{
  PushEventImpl(type, payload, usedBytes, /*bypassFrozen=*/true);
}

void PushModuleLifecycleEvent(skydiag::EventType type, std::string_view moduleBasenameUtf8) noexcept
{
  if (type != skydiag::EventType::kModuleLoad &&
      type != skydiag::EventType::kModuleUnload) {
    return;
  }
  skydiag::EventPayload payload{};
  payload.a = skydiag::hash::Fnv1a64LowerAscii(moduleBasenameUtf8.substr(0, 63));
  PackShortText(moduleBasenameUtf8, payload, /*isUtf8=*/true);
  PushEvent(type, payload, sizeof(payload));
}

void PushThreadLifecycleEvent(
  skydiag::EventType type,
  std::uint32_t threadId,
  std::uint32_t activeThreadCount) noexcept
{
  if (type != skydiag::EventType::kThreadCreate &&
      type != skydiag::EventType::kThreadExit) {
    return;
  }
  skydiag::EventPayload payload{};
  payload.a = threadId;
  payload.b = activeThreadCount;
  if (auto* shm = GetShared()) {
    payload.c = shm->header.state_flags;
  }
  PushEvent(type, payload, sizeof(payload));
}

void PushFirstChanceExceptionEvent(
  std::uint32_t exceptionCode,
  std::uint32_t addressBucket,
  std::string_view moduleBasenameUtf8) noexcept
{
  skydiag::EventPayload payload{};
  payload.a = (static_cast<std::uint64_t>(addressBucket) << 32) | static_cast<std::uint64_t>(exceptionCode);
  PackShortText(moduleBasenameUtf8, payload, /*isUtf8=*/true);
  PushEvent(skydiag::EventType::kFirstChanceException, payload, sizeof(payload));
}

void PushSaveLoadStartEvent(std::string_view saveName) noexcept
{
  static_assert(sizeof(skydiag::SaveLoadStartWords) == sizeof(skydiag::EventPayload));
  const auto words = skydiag::MakeSaveLoadStartPayload(saveName);
  skydiag::EventPayload payload{};
  payload.a = words.a;
  payload.b = words.b;
  payload.c = words.c;
  payload.d = words.d;
  PushEvent(skydiag::EventType::kSaveLoadStart, payload, sizeof(payload));
}

void PushSaveLoadEndEvent(skydiag::SaveLoadResult result) noexcept
{
  skydiag::EventPayload payload{};
  payload.a = static_cast<std::uint64_t>(result);
  PushEvent(skydiag::EventType::kSaveLoadEnd, payload, sizeof(payload));
}

void PushCloseRequestEvent(
  skydiag::CloseRequestKind kind,
  std::uint32_t message,
  std::uint64_t wParam,
  std::uint64_t source) noexcept
{
  skydiag::EventPayload payload{};
  payload.a = static_cast<std::uint64_t>(kind);
  payload.b = message;
  payload.c = wParam;
  payload.d = source;
  PushEventAlways(skydiag::EventType::kCloseRequest, payload, sizeof(payload));
}

}  // namespace skydiag::plugin
