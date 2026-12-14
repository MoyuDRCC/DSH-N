#include "update/semver.h"

#include <algorithm>
#include <charconv>

namespace dsh::update {

namespace {

bool isAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

bool isIdentChar(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
}

bool isAllDigits(std::string_view s) noexcept {
  return !s.empty() && std::all_of(s.begin(), s.end(), isAsciiDigit);
}

std::optional<uint64_t> parseCoreNumber(std::string_view s) noexcept {
  if (s.empty() || (s.size() > 1 && s[0] == '0')) return std::nullopt;
  if (!isAllDigits(s)) return std::nullopt;
  uint64_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
  return val;
}

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

}  // namespace

std::string_view channelToString(UpdateChannel ch) noexcept {
  switch (ch) {
    case UpdateChannel::Stable: return "stable";
    case UpdateChannel::Develop: return "develop";
    case UpdateChannel::Nightly: return "nightly";
  }
  return "stable";
}

std::optional<UpdateChannel> parseUpdateChannel(std::string_view raw) noexcept {
  if (raw == "stable") return UpdateChannel::Stable;
  if (raw == "develop") return UpdateChannel::Develop;
  if (raw == "nightly") return UpdateChannel::Nightly;
  return std::nullopt;
}

UpdateChannel defaultBuildUpdateChannel() noexcept {
#ifdef DSH_DEFAULT_UPDATE_CHANNEL
  if (auto ch = parseUpdateChannel(DSH_DEFAULT_UPDATE_CHANNEL)) return *ch;
#endif
  return UpdateChannel::Stable;
}

bool SemVer::isNightly() const noexcept {
  for (const auto& id : prerelease) {
    const std::string low = toLowerAscii(id);
    if (low == "nightly" || low.starts_with("nightly-") || low.ends_with("-nightly")) return true;
  }
  return false;
}

std::optional<SemVer> parseSemVer(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
  if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
  if (text.empty()) return std::nullopt;

  // 剥离 build 元数据（不参与版本大小比较）
  const size_t plus_pos = text.find('+');
  std::string_view main_part = (plus_pos == std::string_view::npos) ? text : text.substr(0, plus_pos);
  if (plus_pos != std::string_view::npos && plus_pos + 1 >= text.size()) return std::nullopt;

  const size_t dash_pos = main_part.find('-');
  std::string_view core_part = (dash_pos == std::string_view::npos) ? main_part : main_part.substr(0, dash_pos);
  std::string_view pre_part = (dash_pos == std::string_view::npos) ? std::string_view{} : main_part.substr(dash_pos + 1);
  if (dash_pos != std::string_view::npos && pre_part.empty()) return std::nullopt;

  const size_t d1 = core_part.find('.');
  if (d1 == std::string_view::npos) return std::nullopt;
  const size_t d2 = core_part.find('.', d1 + 1);
  if (d2 == std::string_view::npos || core_part.find('.', d2 + 1) != std::string_view::npos) return std::nullopt;

  const auto maj = parseCoreNumber(core_part.substr(0, d1));
  const auto min = parseCoreNumber(core_part.substr(d1 + 1, d2 - d1 - 1));
  const auto pat = parseCoreNumber(core_part.substr(d2 + 1));
  if (!maj || !min || !pat) return std::nullopt;

  SemVer out;
  out.major = *maj;
  out.minor = *min;
  out.patch = *pat;
  out.raw = std::string(main_part);

  if (!pre_part.empty()) {
    size_t pos = 0;
    while (pos <= pre_part.size()) {
      const size_t dot = pre_part.find('.', pos);
      const std::string_view seg =
          (dot == std::string_view::npos) ? pre_part.substr(pos) : pre_part.substr(pos, dot - pos);
      if (seg.empty()) return std::nullopt;
      if (!std::all_of(seg.begin(), seg.end(), isIdentChar)) return std::nullopt;
      if (isAllDigits(seg) && seg.size() > 1 && seg[0] == '0') return std::nullopt;
      out.prerelease.emplace_back(seg);
      if (dot == std::string_view::npos) break;
      pos = dot + 1;
    }
  }
  return out;
}

int compareSemVer(const SemVer& a, const SemVer& b) noexcept {
  if (a.major != b.major) return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;

  // 正式版永远高于同三段号的预发布版
  const bool a_pre = !a.prerelease.empty();
  const bool b_pre = !b.prerelease.empty();
  if (!a_pre && !b_pre) return 0;
  if (!a_pre) return 1;
  if (!b_pre) return -1;

  const size_t n = std::min(a.prerelease.size(), b.prerelease.size());
  for (size_t i = 0; i < n; ++i) {
    const std::string& sa = a.prerelease[i];
    const std::string& sb = b.prerelease[i];
    if (sa == sb) continue;
    const bool na = isAllDigits(sa);
    const bool nb = isAllDigits(sb);
    if (na && nb) {
      // parseSemVer 已拒绝前导零，按位数与字典序比较可精确覆盖任意长度纯数字段
      if (sa.size() != sb.size()) return sa.size() < sb.size() ? -1 : 1;
      return sa < sb ? -1 : 1;
    }
    if (na != nb) return na ? -1 : 1;  // SemVer 2.0.0: 纯数字段 < 含字母段
    return sa < sb ? -1 : 1;
  }
  if (a.prerelease.size() != b.prerelease.size()) {
    return a.prerelease.size() < b.prerelease.size() ? -1 : 1;
  }
  return 0;
}

bool versionMatchesChannel(const SemVer& ver, bool github_prerelease_flag, UpdateChannel ch) noexcept {
  switch (ch) {
    case UpdateChannel::Stable:
      return !github_prerelease_flag && !ver.isPrerelease();
    case UpdateChannel::Develop:
      return !ver.isNightly();
    case UpdateChannel::Nightly:
      return true;
  }
  return false;
}

}  // namespace dsh::update
