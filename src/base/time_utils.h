#pragma once

#include <chrono>
#include <cstdint>

namespace dsh {

inline int64_t nowEpochMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace dsh
