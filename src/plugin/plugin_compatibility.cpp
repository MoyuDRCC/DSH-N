#include "plugin/plugin_compatibility.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "compat/zip_archive.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace dsh::plugin {
namespace {

std::string_view trimView(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

bool isAsciiDigits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool parseUint(std::string_view s, uint64_t& out) {
  if (!isAsciiDigits(s) || (s.size() > 1 && s.front() == '0')) return false;
  uint64_t v = 0;
  for (char c : s) {
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (v > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
    v = v * 10 + digit;
  }
  out = v;
  return true;
}

bool isIdentChars(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
    return std::isalnum(c) != 0 || c == '-';
  });
}

bool validDotIdents(std::string_view s) {
  size_t pos = 0;
  while (pos <= s.size()) {
    const size_t dot = s.find('.', pos);
    const std::string_view part = dot == std::string_view::npos ? s.substr(pos) : s.substr(pos, dot - pos);
    if (!isIdentChars(part)) return false;
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }
  return !s.empty();
}

// 严格 SemVer：major.minor.patch[-prerelease][+build]；不接受通配、范围运算符、空白与 v 前缀
struct ExactSemVer {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  std::string prerelease;
  std::string build;
  bool valid = false;
};

ExactSemVer parseExactSemver(std::string_view raw) {
  ExactSemVer out;
  if (raw.empty()) return out;
  std::string_view main = raw;
  if (const size_t plus = main.find('+'); plus != std::string_view::npos) {
    const std::string_view build = main.substr(plus + 1);
    if (!validDotIdents(build)) return out;
    out.build = std::string(build);
    main = main.substr(0, plus);
  }
  if (const size_t dash = main.find('-'); dash != std::string_view::npos) {
    const std::string_view pre = main.substr(dash + 1);
    if (!validDotIdents(pre)) return out;
    size_t pos = 0;
    while (pos <= pre.size()) {
      const size_t dot = pre.find('.', pos);
      const std::string_view part = dot == std::string_view::npos ? pre.substr(pos) : pre.substr(pos, dot - pos);
      // 数字预发布标识不得有前导零
      if (isAsciiDigits(part) && part.size() > 1 && part.front() == '0') return out;
      if (dot == std::string_view::npos) break;
      pos = dot + 1;
    }
    out.prerelease = std::string(pre);
    main = main.substr(0, dash);
  }
  std::string_view segs[3];
  int count = 0;
  size_t pos = 0;
  while (true) {
    if (count >= 3) return out;
    const size_t dot = main.find('.', pos);
    segs[count] = dot == std::string_view::npos ? main.substr(pos) : main.substr(pos, dot - pos);
    ++count;
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }
  if (count != 3) return out;
  if (!parseUint(segs[0], out.major) || !parseUint(segs[1], out.minor) || !parseUint(segs[2], out.patch)) return out;
  out.valid = true;
  return out;
}

int comparePrerelease(std::string_view a, std::string_view b) {
  if (a.empty() && b.empty()) return 0;
  if (a.empty()) return 1;  // 正式版高于预发布
  if (b.empty()) return -1;
  size_t pa = 0, pb = 0;
  while (pa <= a.size() || pb <= b.size()) {
    const size_t da = a.find('.', pa);
    const size_t db = b.find('.', pb);
    const bool hasA = pa <= a.size();
    const bool hasB = pb <= b.size();
    if (!hasA && !hasB) return 0;
    if (!hasA) return -1;
    if (!hasB) return 1;
    const std::string_view sa = da == std::string_view::npos ? a.substr(pa) : a.substr(pa, da - pa);
    const std::string_view sb = db == std::string_view::npos ? b.substr(pb) : b.substr(pb, db - pb);
    const bool na = isAsciiDigits(sa);
    const bool nb = isAsciiDigits(sb);
    if (na && nb) {
      if (sa.size() != sb.size()) return sa.size() < sb.size() ? -1 : 1;
      if (sa != sb) return sa < sb ? -1 : 1;
    } else if (na != nb) {
      return na ? -1 : 1;  // 数字标识低于字母标识
    } else if (sa != sb) {
      return sa < sb ? -1 : 1;
    }
    if (da == std::string_view::npos && db == std::string_view::npos) return 0;
    if (da == std::string_view::npos) return -1;
    if (db == std::string_view::npos) return 1;
    pa = da + 1;
    pb = db + 1;
  }
  return 0;
}

int compareExactSemvers(const ExactSemVer& a, const ExactSemVer& b) {
  if (a.major != b.major) return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
  return comparePrerelease(a.prerelease, b.prerelease);
}

// 区间内单个版本的宽松解析：允许省略分量与 x/* 通配
struct LooseVersion {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  int parts = 0;
  bool wild_minor = false;
  bool wild_patch = false;
  std::string prerelease;
  bool valid = false;
};

LooseVersion parseLooseVersion(std::string_view tok) {
  LooseVersion out;
  tok = trimView(tok);
  if (!tok.empty() && (tok.front() == 'v' || tok.front() == 'V')) tok.remove_prefix(1);
  if (!tok.empty() && tok.front() == '=') tok.remove_prefix(1);
  if (tok.empty()) return out;
  if (const size_t plus = tok.find('+'); plus != std::string_view::npos) tok = tok.substr(0, plus);
  std::string_view pre;
  if (const size_t dash = tok.find('-'); dash != std::string_view::npos) {
    pre = tok.substr(dash + 1);
    if (!validDotIdents(pre)) return out;
    tok = tok.substr(0, dash);
  }
  bool wild = false;
  size_t pos = 0;
  int idx = 0;
  while (true) {
    if (idx >= 3) return out;
    const size_t dot = tok.find('.', pos);
    const std::string_view seg = dot == std::string_view::npos ? tok.substr(pos) : tok.substr(pos, dot - pos);
    if (!seg.empty() && (seg == "*" || seg == "x" || seg == "X")) {
      wild = true;
      if (idx <= 1) out.wild_minor = true;
      else out.wild_patch = true;
    } else {
      if (wild) return out;
      uint64_t val = 0;
      if (!parseUint(seg, val)) return out;
      if (idx == 0) out.major = val;
      else if (idx == 1) out.minor = val;
      else out.patch = val;
      ++out.parts;
    }
    ++idx;
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }
  if (!pre.empty()) {
    if (out.parts != 3 || wild) return out;
    out.prerelease = std::string(pre);
  }
  out.valid = true;
  return out;
}

enum class CmpOp { Lt, Le, Gt, Ge, Eq };

struct Comparator {
  CmpOp op;
  ExactSemVer version;
};

ExactSemVer filledVersion(const LooseVersion& lv, std::string_view forced_prerelease = {}) {
  ExactSemVer out;
  out.major = lv.major;
  out.minor = lv.minor;
  out.patch = lv.patch;
  out.prerelease = forced_prerelease.empty() ? lv.prerelease : std::string(forced_prerelease);
  out.valid = true;
  return out;
}

void addComparator(std::vector<Comparator>& out, CmpOp op, uint64_t major, uint64_t minor, uint64_t patch,
                   std::string_view prerelease = {}) {
  ExactSemVer v;
  v.major = major;
  v.minor = minor;
  v.patch = patch;
  v.prerelease = std::string(prerelease);
  v.valid = true;
  out.push_back({op, std::move(v)});
}

// includePrerelease 语义（对齐 node-semver replaceXRange/replaceCaret/replaceTilde）：
// 部分版本/通配展开的下界取 -0（最低预发布），使 0.3.0-rc.x 落入 >=0.3 / 0.3.x / ^0.3 / ~0.3 / 0.3 - ... 的范围
void addGeLower(std::vector<Comparator>& out, const LooseVersion& lv, bool full) {
  if (full) out.push_back({CmpOp::Ge, filledVersion(lv)});
  else addComparator(out, CmpOp::Ge, lv.major, lv.minor, lv.patch, "0");
}

void addLtZero(std::vector<Comparator>& out, uint64_t major, uint64_t minor, uint64_t patch) {
  addComparator(out, CmpOp::Lt, major, minor, patch, "0");
}

// 解析单个比较器 token（可带 >= <= > < = ^ ~ ~> 前缀）；返回 false 表示语法不受支持
bool addTokenComparator(std::string_view raw, std::vector<Comparator>& out) {
  std::string_view tok = trimView(raw);
  if (tok.empty()) return false;
  enum class Form { Plain, Caret, Tilde, Ge, Gt, Le, Lt, Eq };
  Form form = Form::Plain;
  if (tok.starts_with("~>")) { form = Form::Tilde; tok.remove_prefix(2); }
  else if (tok.starts_with(">=")) { form = Form::Ge; tok.remove_prefix(2); }
  else if (tok.starts_with("<=")) { form = Form::Le; tok.remove_prefix(2); }
  else if (tok.starts_with(">")) { form = Form::Gt; tok.remove_prefix(1); }
  else if (tok.starts_with("<")) { form = Form::Lt; tok.remove_prefix(1); }
  else if (tok.starts_with("^")) { form = Form::Caret; tok.remove_prefix(1); }
  else if (tok.starts_with("~")) { form = Form::Tilde; tok.remove_prefix(1); }
  else if (tok.starts_with("=")) { form = Form::Eq; tok.remove_prefix(1); }
  const LooseVersion lv = parseLooseVersion(trimView(tok));
  if (!lv.valid) return false;
  const bool any = lv.parts == 0;
  const bool is_full = lv.parts == 3 && !lv.wild_patch;

  switch (form) {
    case Form::Plain:
    case Form::Eq: {
      if (any) return true;  // "*" 匹配任意版本（includePrerelease）
      if (is_full) {
        out.push_back({CmpOp::Eq, filledVersion(lv)});
      } else if (lv.parts == 1) {
        addGeLower(out, lv, false);
        addLtZero(out, lv.major + 1, 0, 0);
      } else if (lv.parts == 2) {
        addGeLower(out, lv, false);
        addLtZero(out, lv.major, lv.minor + 1, 0);
      }
      return true;
    }
    case Form::Caret: {
      if (any) return true;
      addGeLower(out, lv, is_full);
      if (lv.major > 0) addLtZero(out, lv.major + 1, 0, 0);
      else if (lv.parts == 1) addLtZero(out, 1, 0, 0);
      else if (lv.minor > 0) addLtZero(out, 0, lv.minor + 1, 0);
      else if (lv.parts == 2) addLtZero(out, 0, 1, 0);
      else addLtZero(out, 0, 0, lv.patch + 1);
      return true;
    }
    case Form::Tilde: {
      if (any) return true;
      addGeLower(out, lv, is_full);
      if (lv.parts == 1) addLtZero(out, lv.major + 1, 0, 0);
      else addLtZero(out, lv.major, lv.minor + 1, 0);
      return true;
    }
    case Form::Ge: {
      if (any) return true;
      addGeLower(out, lv, is_full);
      return true;
    }
    case Form::Lt: {
      if (any) return false;
      if (is_full) {
        out.push_back({CmpOp::Lt, filledVersion(lv)});
      } else {
        // <partial（如 <0.3）上界必须是 <0.3.0-0，否则 0.3.0-rc.x 会被错误放行
        addLtZero(out, lv.major, lv.minor, lv.patch);
      }
      return true;
    }
    case Form::Gt: {
      if (any) return false;
      if (is_full) {
        out.push_back({CmpOp::Gt, filledVersion(lv)});
      } else if (lv.parts == 1) {
        addComparator(out, CmpOp::Ge, lv.major + 1, 0, 0, "0");
      } else if (lv.parts == 2) {
        addComparator(out, CmpOp::Ge, lv.major, lv.minor + 1, 0, "0");
      } else {
        out.push_back({CmpOp::Gt, filledVersion(lv)});
      }
      return true;
    }
    case Form::Le: {
      if (any) return true;
      if (is_full) {
        out.push_back({CmpOp::Le, filledVersion(lv)});
      } else if (lv.parts == 1) {
        addLtZero(out, lv.major + 1, 0, 0);
      } else if (lv.parts == 2) {
        addLtZero(out, lv.major, lv.minor + 1, 0);
      }
      return true;
    }
  }
  return false;
}

bool comparatorMatches(const Comparator& c, const ExactSemVer& cur) {
  const int cmp = compareExactSemvers(cur, c.version);
  switch (c.op) {
    case CmpOp::Lt: return cmp < 0;
    case CmpOp::Le: return cmp <= 0;
    case CmpOp::Gt: return cmp > 0;
    case CmpOp::Ge: return cmp >= 0;
    case CmpOp::Eq: return cmp == 0;
  }
  return false;
}

bool isPureOperator(std::string_view tok) {
  return tok == ">=" || tok == "<=" || tok == ">" || tok == "<" || tok == "=" || tok == "^" || tok == "~" || tok == "~>";
}

// 解析由空白分隔的比较器集合（单个 || 子句）；allow_prerelease 恒为 true，对齐 rc.4 includePrerelease
bool addClauseComparators(const std::vector<std::string>& toks, std::vector<Comparator>& out) {
  size_t i = 0;
  while (i < toks.size()) {
    // 连字符范围：A - B
    if (i + 2 < toks.size() && toks[i + 1] == "-") {
      const LooseVersion low = parseLooseVersion(toks[i]);
      const LooseVersion high = parseLooseVersion(toks[i + 2]);
      if (!low.valid || !high.valid) return false;
      if (low.parts > 0) {
        if (low.prerelease.empty()) addComparator(out, CmpOp::Ge, low.major, low.minor, low.patch, "0");
        else out.push_back({CmpOp::Ge, filledVersion(low)});
      }
      if (high.parts == 0) {
        // 无上界
      } else if (high.parts == 3 && !high.wild_patch) {
        if (high.prerelease.empty()) addLtZero(out, high.major, high.minor, high.patch + 1);
        else out.push_back({CmpOp::Le, filledVersion(high)});
      } else if (high.parts == 1) {
        addLtZero(out, high.major + 1, 0, 0);
      } else {
        addLtZero(out, high.major, high.minor + 1, 0);
      }
      i += 3;
      continue;
    }
    if (isPureOperator(toks[i])) {
      if (i + 1 >= toks.size()) return false;
      if (!addTokenComparator(toks[i] + toks[i + 1], out)) return false;
      i += 2;
      continue;
    }
    if (!addTokenComparator(toks[i], out)) return false;
    ++i;
  }
  return true;
}

// 语义化范围匹配（rc.4 semver.satisfies(..., {includePrerelease: true}) 子集）
bool satisfiesHostRange(std::string_view runtime_version, std::string_view range_text) {
  const std::string_view range = trimView(range_text);
  if (range.empty()) return false;
  const ExactSemVer cur = parseExactSemver(runtime_version);
  if (!cur.valid) return false;
  size_t pos = 0;
  while (pos <= range.size()) {
    const size_t sep = range.find("||", pos);
    const std::string_view clause = trimView(sep == std::string_view::npos ? range.substr(pos) : range.substr(pos, sep - pos));
    if (!clause.empty()) {
      std::vector<std::string> toks;
      size_t i = 0;
      while (i < clause.size()) {
        while (i < clause.size() && std::isspace(static_cast<unsigned char>(clause[i]))) ++i;
        if (i >= clause.size()) break;
        size_t j = i;
        while (j < clause.size() && !std::isspace(static_cast<unsigned char>(clause[j]))) ++j;
        toks.emplace_back(clause.substr(i, j - i));
        i = j;
      }
      std::vector<Comparator> comps;
      if (addClauseComparators(toks, comps)) {
        bool matched = true;
        for (const auto& c : comps) {
          if (!comparatorMatches(c, cur)) { matched = false; break; }
        }
        if (matched) return true;
      }
    }
    if (sep == std::string_view::npos) break;
    pos = sep + 2;
  }
  return false;
}

bool isValidPluginIdToken(std::string_view id) {
  if (id.empty() || id.size() > 128 || id == "." || id.find("..") != std::string_view::npos) return false;
  if (!std::isalnum(static_cast<unsigned char>(id.front()))) return false;
  for (unsigned char c : id) {
    if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
  }
  return true;
}

// rc.4 PACKAGE_NAME（profile-compatibility.ts）：可带一个 @scope/ 的 npm 包名，小写字母/数字开头，后续允许 . _ -
bool isLowerNpmPackageSegment(std::string_view s) {
  if (s.empty()) return false;
  const auto alnum_lower = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
  if (!alnum_lower(s.front())) return false;
  for (char c : s) {
    if (!(alnum_lower(c) || c == '.' || c == '_' || c == '-')) return false;
  }
  return true;
}

bool isRc4NpmPackageName(std::string_view name) {
  if (name.empty()) return false;
  if (name.front() != '@') return isLowerNpmPackageSegment(name);
  const size_t slash = name.find('/');
  if (slash == std::string_view::npos) return false;
  return isLowerNpmPackageSegment(name.substr(1, slash - 1)) && isLowerNpmPackageSegment(name.substr(slash + 1));
}

// 豁免键 owner 同时接受 DSH-N 插件 id 与 rc.4 npm 包名（含 @scope/name），两套键共享同一文件与精确版本语义
bool isValidExemptionOwner(std::string_view name) {
  return isValidPluginIdToken(name) || isRc4NpmPackageName(name);
}

std::string readTextFile(const std::filesystem::path& p) {
  std::ifstream in(compat::toNativeLongPath(p), std::ios::binary);
  if (!in.is_open()) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

std::string_view hostRuntimeVersion() { return DSH_APP_VERSION; }

bool isExactPluginVersion(std::string_view value) {
  const ExactSemVer v = parseExactSemver(value);
  if (!v.valid) return false;
  // 规范化后必须与原文逐字一致（拒绝前导零、v 前缀等非规范写法）
  std::string canonical = std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
  if (!v.prerelease.empty()) canonical += "-" + v.prerelease;
  if (!v.build.empty()) canonical += "+" + v.build;
  return canonical == value;
}

int compareExactPluginVersion(std::string_view a, std::string_view b) {
  const ExactSemVer va = parseExactSemver(a);
  const ExactSemVer vb = parseExactSemver(b);
  if (!va.valid || !vb.valid) return 0;
  return compareExactSemvers(va, vb);
}

PluginHostRequirement parsePluginHostRequirement(const nlohmann::json& manifest_json) {
  PluginHostRequirement req;
  if (!manifest_json.is_object()) {
    req.invalid_reason = "Plugin manifest must be an object";
    return req;
  }
  if (manifest_json.contains("engines")) {
    const auto& engines = manifest_json["engines"];
    if (!engines.is_object()) {
      req.invalid_reason = "Plugin manifest engines must be an object";
      return req;
    }
    if (engines.contains("dsh")) {
      if (!engines["dsh"].is_string()) {
        req.invalid_reason = "Plugin manifest engines.dsh must be a string";
        return req;
      }
      req.has_engines_dsh = true;
      req.engines_dsh = engines["dsh"].get<std::string>();
    }
  }
  if (req.has_engines_dsh) return req;  // rc.4：engines.dsh 单独决定，忽略 peerDependencies
  if (!manifest_json.contains("peerDependencies")) return req;
  const auto& peers = manifest_json["peerDependencies"];
  if (!peers.is_object()) {
    req.invalid_reason = "Plugin manifest peerDependencies must be an object";
    return req;
  }
  for (auto it = peers.begin(); it != peers.end(); ++it) {
    if (!it.value().is_string()) {
      req.invalid_reason = "Plugin manifest peerDependencies[" + it.key() + "] must be a string";
      return req;
    }
    if (it.key() != "@deepseek-ai/dsh" && !it.key().starts_with("@deepseek-ai/dsh-")) continue;
    req.dsh_peers.emplace_back(it.key(), it.value().get<std::string>());
  }
  return req;
}

PluginHostRequirement readPluginHostRequirementFromDir(const std::filesystem::path& bundle_dir) {
  PluginHostRequirement req;
  const std::string text = readTextFile(bundle_dir / "plugin.json");
  if (text.empty()) {
    req.invalid_reason = "plugin.json cannot be read";
    return req;
  }
  try {
    return parsePluginHostRequirement(nlohmann::json::parse(text));
  } catch (const std::exception& e) {
    req.invalid_reason = std::string("plugin.json is not valid JSON: ") + e.what();
    return req;
  }
}

PluginHostRequirement readPluginHostRequirementFromPackage(const std::filesystem::path& pkg_path) {
  PluginHostRequirement req;
  auto entries = compat::readZipEntries(pkg_path, {"plugin.json"});
  if (!entries) {
    req.invalid_reason = entries.error().message;
    return req;
  }
  const auto it = entries.value().find("plugin.json");
  if (it == entries.value().end()) {
    req.invalid_reason = "Archive does not contain plugin.json";
    return req;
  }
  try {
    return parsePluginHostRequirement(nlohmann::json::parse(it->second));
  } catch (const std::exception& e) {
    req.invalid_reason = std::string("plugin.json is not valid JSON: ") + e.what();
    return req;
  }
}

PluginHostCompatibility evaluatePluginHostCompatibility(
    const std::string& id, const std::string& version, const PluginHostRequirement& requirement,
    const std::map<std::string, std::vector<std::string>>& exemptions) {
  PluginHostCompatibility out;
  out.declared = requirement.has_engines_dsh || !requirement.dsh_peers.empty() || !requirement.invalid_reason.empty();
  const std::string runtime(hostRuntimeVersion());
  if (!requirement.invalid_reason.empty()) {
    out.compatible = false;
    out.warning = "Plugin " + id + "@" + version + " declares dsh requirements that cannot be validated: " +
                  requirement.invalid_reason;
    return out;
  }
  nlohmann::json unmet = nlohmann::json::object();
  if (requirement.has_engines_dsh) {
    if (!satisfiesHostRange(runtime, requirement.engines_dsh)) {
      unmet["engines.dsh"] = requirement.engines_dsh;
    }
  } else {
    for (const auto& [name, range] : requirement.dsh_peers) {
      const bool workspace_alias = range == "workspace:^" || range == "workspace:~" || range == "workspace:*";
      if (!workspace_alias && !satisfiesHostRange(runtime, range)) unmet[name] = range;
    }
  }
  if (unmet.empty()) return out;
  out.unmet = unmet;
  const std::string key = id + "@" + version;
  if (auto it = exemptions.find(key); it != exemptions.end()) {
    out.exempted = std::find(it->second.begin(), it->second.end(), runtime) != it->second.end();
  }
  out.compatible = out.exempted;
  out.warning = "Plugin " + key + " is incompatible with dsh " + runtime + ": requirements " + unmet.dump() +
                ". Running it may cause crashes or data loss. Update the plugin or install a plugin version compatible with this dsh runtime. "
                "To accept this risk explicitly, grant the exact-version exemption for " + key + " on dsh " + runtime +
                " with `dsh_cli --plugins allow-version` or the plugin manager, then retry the installation or restart dsh. "
                "Exact-version exemption: " + (out.exempted ? "active" : "not active") + ".";
  return out;
}

std::string unsupportedRuntimeDiagnostic(std::string_view runtime_type) {
  if (runtime_type.empty() || runtime_type == "native" || runtime_type == "script") return {};
  if (runtime_type == "command") {
    return "runtime.type \"command\" is an MCP server declaration, not an equivalent plugin runtime: it cannot use the host API, UI slots or hooks. Configure the MCP server directly instead of installing it as a plugin.";
  }
  // 未知运行时类型不得静默降级为只注册页面：与 command 一样在安装/更新/激活前明确拒绝
  return "runtime.type \"" + std::string(runtime_type) +
         "\" is not supported by this host: it is not a plugin runtime that can be activated. Supported runtimes are declarative (runtime omitted), \"script\" and \"native\".";
}

std::filesystem::path compatibilityFilePath(const std::filesystem::path& dsh_home) {
  return dsh_home / "profiles" / "desktop" / "compatibility.json";
}

VersionExemptionFile readVersionExemptions(const std::filesystem::path& dsh_home) {
  VersionExemptionFile out;
  const auto file = compatibilityFilePath(dsh_home);
  const std::string file_u8 = utf::wideToUtf8(file.wstring());
  std::error_code ec;
  if (!std::filesystem::exists(compat::toNativeLongPath(file), ec)) return out;
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) {
    out.warnings.push_back(file_u8 + " cannot be read; treating the profile as having no exemptions");
    out.rewritable = false;
    return out;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  nlohmann::json value;
  try {
    value = nlohmann::json::parse(ss.str());
  } catch (const std::exception& e) {
    out.warnings.push_back(file_u8 + " is not valid JSON (" + e.what() + "); treating the profile as having no exemptions");
    out.rewritable = false;
    return out;
  }
  if (!value.is_object()) {
    out.warnings.push_back(file_u8 + " must map exact plugin-id@version or npm package-name@version keys to DSH version lists; treating the profile as having no exemptions");
    out.rewritable = false;
    return out;
  }
  for (auto it = value.begin(); it != value.end(); ++it) {
    const std::string& key = it.key();
    const size_t sep = key.rfind('@');
    const std::string name = sep == std::string::npos ? std::string{} : key.substr(0, sep);
    const std::string ver = sep == std::string::npos ? std::string{} : key.substr(sep + 1);
    if (sep == std::string::npos || sep == 0 || !isValidExemptionOwner(name) || !isExactPluginVersion(ver)) {
      out.warnings.push_back(file_u8 + ": \"" + key + "\" is not an exact plugin-id@version or npm package-name@version key; the record is ignored");
      continue;
    }
    bool ok = it.value().is_array();
    std::vector<std::string> versions;
    if (ok) {
      for (const auto& v : it.value()) {
        if (!v.is_string() || !isExactPluginVersion(v.get<std::string>())) {
          ok = false;
          break;
        }
        versions.push_back(v.get<std::string>());
      }
    }
    if (!ok) {
      out.warnings.push_back(file_u8 + ": " + key + " must contain a list of exact DSH versions; the record is ignored");
      continue;
    }
    out.exemptions[key] = std::move(versions);
  }
  out.rewritable = out.warnings.empty();
  return out;
}

Result<void> writeVersionExemption(const std::filesystem::path& dsh_home, std::string_view package_version,
                                   std::string_view runtime_version, bool enabled, bool accept_risk) {
  const size_t sep = package_version.rfind('@');
  const std::string name = sep == std::string_view::npos ? std::string{} : std::string(package_version.substr(0, sep));
  const std::string version = sep == std::string_view::npos ? std::string{} : std::string(package_version.substr(sep + 1));
  if (sep == std::string_view::npos || sep == 0 || !isValidExemptionOwner(name) || !isExactPluginVersion(version) ||
      !isExactPluginVersion(runtime_version)) {
    return Error::make(ErrorDomain::Format, "INVALID_VERSION_EXEMPTION",
                       "Version exemptions require an exact plugin-id@version or npm package-name@version and an exact DSH runtime version");
  }
  if (enabled && !accept_risk) {
    return Error::make(ErrorDomain::Format, "CONSENT_REQUIRED",
                       "Incompatible plugins may cause crashes or data loss. To grant this exact-version exemption, explicitly acknowledge the risk with --accept-risk (acceptRisk: true).");
  }
  const std::string current(hostRuntimeVersion());
  if (enabled && runtime_version != current) {
    return Error::make(ErrorDomain::Format, "STALE_RUNTIME_VERSION",
                       "Cannot approve DSH " + std::string(runtime_version) + ": this application runs DSH " + current +
                           ". Use --dsh-version " + current + ".");
  }
  const auto path = compatibilityFilePath(dsh_home);
  // 跨进程锁内完成读-改-写，避免并发 CLI/桌面进程互相覆盖豁免记录
  auto lock = compat::FileLock::acquire(path, 5'000);
  if (!lock) return lock.error();
  VersionExemptionFile file = readVersionExemptions(dsh_home);
  if (!file.rewritable) {
    std::string joined;
    for (const auto& w : file.warnings) joined += (joined.empty() ? "" : "\n") + w;
    return Error::make(ErrorDomain::Format, "COMPATIBILITY_FILE_NOT_REWRITABLE",
                       "compatibility.json must be repaired before exemptions change:\n" + joined);
  }
  auto& versions = file.exemptions[std::string(package_version)];
  const std::string target(runtime_version);
  if (enabled) {
    if (std::find(versions.begin(), versions.end(), target) == versions.end()) versions.push_back(target);
  } else {
    // 撤销必须按 --dsh-version 指定（可为历史）宿主版本精确移除，而不是只清当前版本
    versions.erase(std::remove(versions.begin(), versions.end(), target), versions.end());
    if (versions.empty()) file.exemptions.erase(std::string(package_version));
  }
  nlohmann::json doc = nlohmann::json::object();
  for (const auto& [key, list] : file.exemptions) doc[key] = list;
  const std::string text = doc.dump(2) + "\n";
  auto written = compat::writeFileAtomic(path, text, false);
  if (!written) {
    return Error::make(ErrorDomain::Io, "WRITE_COMPATIBILITY_FAILED",
                       "Cannot write compatibility.json: " + written.error().message);
  }
  return Result<void>::success();
}

}  // namespace dsh::plugin
