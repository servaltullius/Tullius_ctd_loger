#pragma once

#include <Windows.h>

#include <thread>

namespace skydiag::plugin {

inline void StopOwnedJThread(std::jthread*& worker, const wchar_t* failureNote) noexcept
{
  auto* owned = worker;
  worker = nullptr;
  if (!owned) {
    return;
  }
  try {
    owned->request_stop();
    if (owned->joinable()) {
      if (owned->get_id() == std::this_thread::get_id()) {
        owned->detach();
      } else {
        owned->join();
      }
    }
  } catch (...) {
    OutputDebugStringW(failureNote);
  }
  if (!owned->joinable()) {
    delete owned;
  }
}

}  // namespace skydiag::plugin
