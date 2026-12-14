#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::update {

// 与原版 DSH 一致的三档更新渠道
enum class UpdateChannel : uint8_t {
  Stable,
  Develop,
  Nightly,
};

std::string_view channelToString(UpdateChannel ch) noexcept;
std::optional<UpdateChannel> parseUpdateChannel(std::string_view raw) noexcept;
UpdateChannel defaultBuildUpdateChannel() noexcept;

// 严格 SemVer 2.0.0 版本结构（支持预发布段逐项比较）
struct SemVer {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  std::vector<std::string> prerelease;  // 空表示正式版
  std::string raw;                      // 归一化无前导 'v' 版本串

  bool isPrerelease() const noexcept { return !prerelease.empty(); }
  // 判定是否为每日构建版本（预发布标识符包含 "nightly"）
  bool isNightly() const noexcept;
};

// 解析 SemVer 2.0.0 字符串（允许可选前导 'v'/'V' 与 '+build' 元数据）
std::optional<SemVer> parseSemVer(std::string_view text);

// SemVer 2.0.0 严格大小比较：返回 -1 / 0 / 1
int compareSemVer(const SemVer& a, const SemVer& b) noexcept;

inline bool operator==(const SemVer& a, const SemVer& b) noexcept { return compareSemVer(a, b) == 0; }
inline bool operator<(const SemVer& a, const SemVer& b) noexcept { return compareSemVer(a, b) < 0; }
inline bool operator>(const SemVer& a, const SemVer& b) noexcept { return compareSemVer(a, b) > 0; }

// 判定目标版本是否属于指定更新渠道（对齐原版 allowPrerelease=true 策略：正式版始终高于同号预发布并覆盖全部渠道）
bool versionMatchesChannel(const SemVer& ver, bool github_prerelease_flag, UpdateChannel ch) noexcept;

}  // namespace dsh::update
