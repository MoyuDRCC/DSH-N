#pragma once

#include "update/update_coordinator.h"

#include <cstdint>

namespace dsh::update::detail {

constexpr uint64_t kMaxUnknownDownloadBytes = 512ULL * 1024ULL * 1024ULL;

int64_t readEnvDurationMs(const char* name, int64_t fallback, int64_t min_val, int64_t max_val = 86'400'000);
bool envTruthy(const char* name);
bool isNetworkError(const Error& err) noexcept;
void clearErrorFields(UpdateSnapshot& s) noexcept;
void clearTargetFields(UpdateSnapshot& s) noexcept;
unsigned long winErrFromEc(const std::error_code& ec) noexcept;

}  // namespace dsh::update::detail
