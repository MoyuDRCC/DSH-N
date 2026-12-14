#pragma once

#include "agent/multi/tz_zoneinfo.h"
#include "base/result.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::agent::detail {

struct RRuleEvalSummary {
  std::string normalized_text;
  std::string tz_name = "UTC";
  std::optional<int64_t> latest_le;
  std::optional<int64_t> first_gt;
};

// 解析并求值双行 DTSTART + RFC 5545 RRULE 在 pivot_ms 锚点的最后一次 <= pivot 与首次 > pivot 瞬时
Result<RRuleEvalSummary> parseAndEvaluateRRule(std::string_view raw_text, int64_t pivot_ms);

}  // namespace dsh::agent::detail
