#include "plugin/builtins/builtin_registrars.h"

#include "agent/surface.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_search_service.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <list>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

namespace {

constexpr const char* kSessionQueryGuidance =
    "Use session_search to find relevant work from prior sessions, or session_event_search to search earlier events in one session. "
    "Search results are cursor-free and workspace-scoped. Follow a useful hit with session_trace, session_event_trace, or session_event_read when you need lineage, relationships, or exact data.";

std::string trimAscii(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}
std::string normalizeWhitespaceLine(std::string_view s) {
  std::string out; out.reserve(s.size());
  bool prev_sp = true;
  for (unsigned char c : s) {
    if (c <= 0x20 || c == 0x7F) { if (!prev_sp) { out.push_back(' '); prev_sp = true; } }
    else { out.push_back(static_cast<char>(c)); prev_sp = false; }
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}
std::string normalizePathKey(std::string_view p) {
  std::string out(p);
  for (char& c : out) {
    if (c == '\\') c = '/';
#ifdef _WIN32
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  }
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}
size_t findCaseInsensitive(std::string_view hay, std::string_view needle, size_t start = 0) {
  if (needle.empty()) return start <= hay.size() ? start : std::string_view::npos;
  if (start > hay.size() || hay.size() - start < needle.size()) return std::string_view::npos;
  auto it = std::search(hay.begin() + static_cast<ptrdiff_t>(start), hay.end(), needle.begin(), needle.end(),
                        [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
  return it == hay.end() ? std::string_view::npos : static_cast<size_t>(it - hay.begin());
}

// 统计不区分大小写的不重叠子串命中次数（用于无词元匹配时的回退打分）
uint32_t countCaseInsensitiveOccurrences(std::string_view hay, std::string_view needle) {
  if (needle.empty() || hay.size() < needle.size()) return 0;
  uint32_t cnt = 0;
  for (size_t pos = 0; (pos = findCaseInsensitive(hay, needle, pos)) != std::string_view::npos; pos += needle.size()) {
    ++cnt;
  }
  return cnt;
}

// 解码当前位置的 UTF-8 码点与字节长度；非法序列按 1 字节跳过
size_t decodeUtf8Codepoint(std::string_view sv, size_t pos, uint32_t& cp) noexcept {
  const unsigned char b0 = static_cast<unsigned char>(sv[pos]);
  if (b0 < 0x80u) { cp = b0; return 1; }
  size_t len = 1;
  uint32_t val = 0;
  if ((b0 & 0xE0u) == 0xC0u) { len = 2; val = b0 & 0x1Fu; }
  else if ((b0 & 0xF0u) == 0xE0u) { len = 3; val = b0 & 0x0Fu; }
  else if ((b0 & 0xF8u) == 0xF0u) { len = 4; val = b0 & 0x07u; }
  else { cp = 0xFFFDu; return 1; }
  if (pos + len > sv.size()) { cp = 0xFFFDu; return 1; }
  for (size_t k = 1; k < len; ++k) {
    const unsigned char bk = static_cast<unsigned char>(sv[pos + k]);
    if ((bk & 0xC0u) != 0x80u) { cp = 0xFFFDu; return 1; }
    val = (val << 6) | (bk & 0x3Fu);
  }
  cp = val;
  return len;
}

bool isUnicodeSeparatorOrPunct(uint32_t cp) noexcept {
  return (cp >= 0x2000u && cp <= 0x206Fu) || (cp >= 0x3000u && cp <= 0x303Fu) ||
         (cp >= 0xFF01u && cp <= 0xFF0Fu) || (cp >= 0xFF1Au && cp <= 0xFF20u) ||
         (cp >= 0xFF3Bu && cp <= 0xFF40u) || (cp >= 0xFF5Bu && cp <= 0xFF65u);
}

// 轻量中英文混合分词器：
// - ASCII 字母数字按词元切分并转小写；
// - 非 ASCII（含 CJK 汉字/假名/韩文）连续段提取 2-gram；建索引时额外记录 1-gram 以支持单字查询精确命中。
template <typename EmitFn>
void tokenizeSearchText(std::string_view text, bool for_query, EmitFn&& emit) {
  std::string ascii_tok;
  std::vector<std::pair<size_t, size_t>> non_ascii_run;

  auto flushAscii = [&]() {
    if (!ascii_tok.empty()) {
      emit(std::string_view(ascii_tok));
      ascii_tok.clear();
    }
  };
  auto flushNonAscii = [&]() {
    if (non_ascii_run.empty()) return;
    if (for_query) {
      if (non_ascii_run.size() == 1) {
        emit(text.substr(non_ascii_run[0].first, non_ascii_run[0].second));
      } else {
        for (size_t i = 0; i + 1 < non_ascii_run.size(); ++i) {
          emit(text.substr(non_ascii_run[i].first, non_ascii_run[i].second + non_ascii_run[i + 1].second));
        }
      }
    } else {
      for (size_t i = 0; i < non_ascii_run.size(); ++i) {
        emit(text.substr(non_ascii_run[i].first, non_ascii_run[i].second));
        if (i + 1 < non_ascii_run.size()) {
          emit(text.substr(non_ascii_run[i].first, non_ascii_run[i].second + non_ascii_run[i + 1].second));
        }
      }
    }
    non_ascii_run.clear();
  };

  for (size_t i = 0; i < text.size();) {
    const unsigned char b = static_cast<unsigned char>(text[i]);
    if (b < 0x80u) {
      flushNonAscii();
      if (std::isalnum(b)) ascii_tok.push_back(static_cast<char>(std::tolower(b)));
      else flushAscii();
      ++i;
    } else {
      flushAscii();
      uint32_t cp = 0;
      const size_t len = decodeUtf8Codepoint(text, i, cp);
      if (cp == 0xFFFDu || isUnicodeSeparatorOrPunct(cp)) flushNonAscii();
      else non_ascii_run.emplace_back(i, len);
      i += len;
    }
  }
  flushAscii();
  flushNonAscii();
}

std::vector<std::string> tokenizeQueryUnique(std::string_view query) {
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;
  tokenizeSearchText(query, true, [&](std::string_view tok) {
    std::string s(tok);
    if (seen.insert(s).second) out.push_back(std::move(s));
  });
  return out;
}

// 以命中位置为中心按 UTF-8 码点向两侧展开约 240 字符的上下文摘要（支持多词元命中自动定位首个命中词）
std::string buildCenteredMatchSnippet(std::string_view raw_text,
                                      std::string_view query,
                                      const std::vector<std::string>& query_tokens = {},
                                      size_t window_chars = 240) {
  const std::string line = normalizeWhitespaceLine(raw_text);
  if (line.empty()) return {};
  auto isCont = [](unsigned char b) { return (b & 0xC0u) == 0x80u; };
  auto moveCp = [&](size_t pos, size_t n, bool back, size_t& moved) {
    for (moved = 0; moved < n && (back ? pos > 0 : pos < line.size()); ++moved) {
      if (back) { --pos; while (pos > 0 && isCont(static_cast<unsigned char>(line[pos]))) --pos; }
      else { ++pos; while (pos < line.size() && isCont(static_cast<unsigned char>(line[pos]))) ++pos; }
    }
    return pos;
  };
  size_t hp = findCaseInsensitive(line, query);
  size_t match_bytes = query.size();
  if (hp == std::string_view::npos) {
    for (const auto& tok : query_tokens) {
      if (const size_t p = findCaseInsensitive(line, tok); p != std::string_view::npos && p < hp) {
        hp = p;
        match_bytes = tok.size();
      }
    }
  }
  hp = (hp == std::string_view::npos) ? 0 : hp;
  while (hp > 0 && isCont(static_cast<unsigned char>(line[hp]))) --hp;
  size_t he = std::min(line.size(), hp + match_bytes), mcps = 0, ws = hp, we = he, moved = 0;
  while (he < line.size() && isCont(static_cast<unsigned char>(line[he]))) ++he;
  for (size_t i = hp; i < he; ++i) if (!isCont(static_cast<unsigned char>(line[i]))) ++mcps;
  if (mcps >= window_chars) { we = moveCp(hp, window_chars, false, moved); }
  else {
    const size_t rem = window_chars - mcps, wb = rem / 2;
    size_t gb = 0, ga = 0, wa = rem - wb;
    ws = moveCp(hp, wb, true, gb);
    we = moveCp(he, wa + (wb - gb), false, ga);
    if (ga < wa + (wb - gb) && ws > 0) ws = moveCp(ws, wa + (wb - gb) - ga, true, moved);
  }
  return std::string(ws > 0 ? "…" : "") + line.substr(ws, we - ws) + (we < line.size() ? "…" : "");
}

// 解析带时区偏移或 Z 的 ISO-8601 时间戳为毫秒纪元时间
std::optional<int64_t> parseIso8601EpochMs(std::string_view raw) {
  if (raw.find('\0') != std::string_view::npos) return std::nullopt;
  const std::string s = trimAscii(raw);
  if (s.size() < 16) return std::nullopt;
  auto dig = [&](size_t off, size_t len, int& out) -> bool {
    if (off + len > s.size()) return false;
    int v = 0;
    for (size_t i = 0; i < len; ++i) { if (s[off + i] < '0' || s[off + i] > '9') return false; v = v * 10 + (s[off + i] - '0'); }
    out = v; return true;
  };
  int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0, ms = 0, tz = 0;
  if (!dig(0, 4, yr) || s[4] != '-' || !dig(5, 2, mo) || s[7] != '-' || !dig(8, 2, dy) ||
      (s[10] != 'T' && s[10] != 't' && s[10] != ' ') || !dig(11, 2, hr) || s[13] != ':' || !dig(14, 2, mn)) return std::nullopt;
  size_t pos = 16;
  if (pos < s.size() && s[pos] == ':') {
    if (!dig(pos + 1, 2, sc)) return std::nullopt;
    pos += 3;
    if (pos < s.size() && s[pos] == '.') {
      ++pos; int f = 0;
      while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) { if (f < 3) { ms = ms * 10 + (s[pos] - '0'); ++f; } ++pos; }
      while (f > 0 && f < 3) { ms *= 10; ++f; }
    }
  }
  if (pos < s.size() && (s[pos] == 'Z' || s[pos] == 'z')) ++pos;
  else if (pos + 6 <= s.size() && (s[pos] == '+' || s[pos] == '-') && s[pos + 3] == ':') {
    int oh = 0, om = 0;
    if (!dig(pos + 1, 2, oh) || !dig(pos + 4, 2, om) || oh > 23 || om > 59) return std::nullopt;
    tz = (s[pos] == '+' ? 1 : -1) * (oh * 60 + om); pos += 6;
  } else return std::nullopt;
  const std::chrono::year_month_day ymd{std::chrono::year{yr}, std::chrono::month{static_cast<unsigned>(mo)},
                                        std::chrono::day{static_cast<unsigned>(dy)}};
  if (pos != s.size() || !ymd.ok() || hr > 23 || mn > 59 || sc > 59) return std::nullopt;
  return (static_cast<int64_t>(std::chrono::sys_days{ymd}.time_since_epoch().count()) * 86400LL +
          hr * 3600LL + mn * 60LL + sc - tz * 60LL) * 1000LL + ms;
}

// 统一参数校验：拦截 NUL、空白查询、空数组、负数整数与时间/序号倒置
bool parseSearchQuery(const nlohmann::json& args, std::string& out, std::string& err) {
  if (!args.contains("query") || !args["query"].is_string()) { err = "query must be a string"; return false; }
  const std::string& raw = args["query"].get_ref<const std::string&>();
  if (raw.find('\0') != std::string::npos) { err = "query must not contain NUL"; return false; }
  if ((out = normalizeWhitespaceLine(raw)).empty()) { err = "session-search query must contain non-whitespace text"; return false; }
  return true;
}
bool parseNonNegInt(const nlohmann::json& args, const char* k, bool req, std::optional<int64_t>& out, std::string& err) {
  if (!args.contains(k) || args[k].is_null()) {
    if (req) { err = std::string(k) + " must be a non-negative integer"; return false; }
    out.reset(); return true;
  }
  if (!args[k].is_number_integer() || args[k].get<int64_t>() < 0) { err = std::string(k) + " must be a non-negative integer"; return false; }
  out = args[k].get<int64_t>(); return true;
}
bool parseIsoRange(const nlohmann::json& args, const char* fk, const char* tk,
                   std::optional<int64_t>& from, std::optional<int64_t>& to, std::string& err) {
  auto one = [&](const char* k, std::optional<int64_t>& dst) {
    if (!args.contains(k) || args[k].is_null()) return true;
    if (!args[k].is_string()) { err = std::string(k) + " must be an ISO-8601 timestamp"; return false; }
    if (!(dst = parseIso8601EpochMs(args[k].get_ref<const std::string&>()))) { err = "Invalid ISO-8601 timestamp for " + std::string(k); return false; }
    return true;
  };
  if (!one(fk, from) || !one(tk, to)) return false;
  if (from && to && *from > *to) { err = std::string(fk) + " must be <= " + tk; return false; }
  return true;
}
bool parseNonEmptySet(const nlohmann::json& args, const char* k, std::unordered_set<std::string>& out,
                      bool& supplied, std::string& err, const std::unordered_set<std::string>* allowed = nullptr) {
  supplied = false;
  if (!args.contains(k) || args[k].is_null()) return true;
  supplied = true;
  if (!args[k].is_array() || args[k].empty()) { err = std::string(k) + " must contain at least one value when supplied"; return false; }
  for (const auto& item : args[k]) {
    if (!item.is_string()) { err = std::string(k) + " items must be strings"; return false; }
    const std::string& v = item.get_ref<const std::string&>();
    if (v.find('\0') != std::string::npos) { err = std::string(k) + " items must not contain NUL"; return false; }
    if (allowed && !allowed->contains(v)) { err = "Invalid value in " + std::string(k) + ": " + v; return false; }
    out.insert(v);
  }
  return true;
}

// 解析上游 fields：保留请求顺序并去重；空数组或未知字段按 INVALID_FILTER 拒绝。
bool parseFieldList(const nlohmann::json& args, std::optional<std::vector<compat::SessionSearchField>>& out,
                    std::string& err) {
  if (!args.contains("fields") || args["fields"].is_null()) { out.reset(); return true; }
  if (!args["fields"].is_array() || args["fields"].empty()) {
    err = "SESSION_SEARCH_INVALID_FILTER: fields must contain at least one value when supplied";
    return false;
  }
  std::vector<compat::SessionSearchField> fields;
  std::unordered_set<int> seen;
  for (const auto& item : args["fields"]) {
    if (!item.is_string()) { err = "SESSION_SEARCH_INVALID_FILTER: fields items must be strings"; return false; }
    auto field = compat::parseSessionSearchField(item.get_ref<const std::string&>());
    if (!field.has_value()) {
      err = "SESSION_SEARCH_INVALID_FILTER: Invalid value in fields: " + item.get<std::string>();
      return false;
    }
    if (seen.insert(static_cast<int>(*field)).second) fields.push_back(*field);
  }
  out = std::move(fields);
  return true;
}

// 上游 tool-session-query 的 indexedFields 过滤：请求字段中仅保留本部署索引的字段；全未索引则报错。
bool filterIndexedFields(const compat::SessionSearchService& service,
                         const std::optional<std::vector<compat::SessionSearchField>>& requested,
                         std::optional<std::vector<compat::SessionSearchField>>& out, std::string& err) {
  if (!requested.has_value()) { out.reset(); return true; }
  const auto caps = service.capabilities();
  if (!caps.enabled) { out = requested; return true; }
  std::vector<compat::SessionSearchField> kept;
  for (const auto field : *requested) {
    if (std::find(caps.indexed_fields.begin(), caps.indexed_fields.end(), field) != caps.indexed_fields.end()) {
      kept.push_back(field);
    }
  }
  if (kept.empty()) {
    std::string names;
    for (const auto field : caps.indexed_fields) {
      if (!names.empty()) names += ", ";
      names += compat::sessionSearchFieldName(field);
    }
    err = "SESSION_SEARCH_INVALID_FILTER: none of the requested fields is indexed in this deployment; indexed fields: " + names;
    return false;
  }
  out = std::move(kept);
  return true;
}

constexpr const char* kSearchIncompleteNote =
    "The search index covers only part of the stored history. Some matches may be missing.";
constexpr const char* kSearchCapNote =
    "Result cap reached. Narrow the query or add filters to find additional matches.";

std::string formatSearchTime(int64_t epoch_ms) { return compat::formatIso8601Utc(epoch_ms); }

std::string formatSessionSearchText(const compat::SessionSearchResult& result,
                                    const std::unordered_set<std::string>& authorized_ids) {
  if (result.items.empty()) {
    std::string out = "No prior session matches found.";
    if (!result.complete) { out += "\n\n"; out += kSearchIncompleteNote; }
    return out;
  }
  std::string out = "Session search results (" + std::to_string(result.items.size()) + "):";
  for (size_t i = 0; i < result.items.size(); ++i) {
    const auto& hit = result.items[i];
    std::string parent = "root";
    if (hit.parent_session.has_value()) {
      parent = authorized_ids.contains(*hit.parent_session) ? *hit.parent_session : std::string("[outside workspace]");
    }
    const std::string title = hit.title.has_value() && !hit.title->empty() ? *hit.title : std::string("untitled");
    const std::string location = hit.match.seq.has_value() ? ("seq " + std::to_string(*hit.match.seq)) : std::string("title");
    out += "\n\n" + std::to_string(i + 1) + ". Session " + hit.session_id + " — " + title;
    out += "\n   Created: " + formatSearchTime(hit.created_at);
    out += "\n   Parent: " + parent;
    out += "\n   Match: " + location + " | " + compat::sessionSearchFieldName(hit.match.field) + " | " + formatSearchTime(hit.match.time);
    out += "\n   Snippet: " + hit.match.snippet;
  }
  if (result.has_more) { out += "\n\n"; out += kSearchCapNote; }
  if (!result.complete) { out += "\n\n"; out += kSearchIncompleteNote; }
  return out;
}

std::string formatEventSearchText(const std::string& session_id, const std::string& title,
                                  const compat::SessionSearchWithinResult& result) {
  const std::string shown_title = title.empty() ? std::string("untitled") : title;
  std::string out = "Session " + session_id + " — " + shown_title;
  if (result.items.empty()) {
    out += "\n\nNo prior event matches found.";
    if (!result.complete) { out += "\n\n"; out += kSearchIncompleteNote; }
    return out;
  }
  out += "\n\nEvent search results (" + std::to_string(result.items.size()) + "):";
  for (size_t i = 0; i < result.items.size(); ++i) {
    const auto& hit = result.items[i];
    const std::string location = hit.seq.has_value() ? ("seq " + std::to_string(*hit.seq)) : std::string("title");
    out += "\n" + std::to_string(i + 1) + ". " + location + " | " + compat::sessionSearchFieldName(hit.field) + " | " + formatSearchTime(hit.time);
    out += "\n   Snippet: " + hit.snippet;
  }
  if (result.has_more) { out += "\n\n"; out += kSearchCapNote; }
  if (!result.complete) { out += "\n\n"; out += kSearchIncompleteNote; }
  return out;
}

struct EventFilterSpec {
  std::optional<uint64_t> seq_from, seq_to;
  std::optional<int64_t> time_from, time_to;
  std::unordered_set<std::string> types, surfaces;

  bool matchesFields(uint64_t seq, int64_t time_ms, const std::string& type, const std::string& surface) const {
    return (!seq_from || seq >= *seq_from) && (!seq_to || seq <= *seq_to) &&
           (!time_from || time_ms >= *time_from) && (!time_to || time_ms <= *time_to) &&
           (types.empty() || types.contains(type)) && (surfaces.empty() || surfaces.contains(surface));
  }
};

struct AuthorizedSessionRecord {
  compat::SessionHeader header;
  std::string title;
  std::filesystem::path log_path;
  bool is_live = false, is_persisted = false;
};

struct IndexedEventDoc {
  uint64_t seq = 0;
  int64_t time_ms = 0;
  std::string type;
  std::string surface;
  std::string text;
  size_t doc_len = 0;
};

struct PostingEntry {
  uint32_t doc_idx = 0;
  uint32_t tf = 0;
};

struct SessionCacheStamp {
  int64_t mtime_ns = 0;
  uint64_t file_size = 0;
  bool is_live = false;
  size_t live_event_count = 0;
  uint64_t live_next_seq = 0;
  bool operator==(const SessionCacheStamp&) const noexcept = default;
};

struct IndexedSession {
  SessionCacheStamp stamp;
  std::string title;
  uint64_t open_step_cutoff_seq = UINT64_MAX;
  size_t approx_bytes = 0;
  std::vector<IndexedEventDoc> docs;
  std::unordered_map<std::string, std::vector<PostingEntry>> postings;
};

struct ScoredEventHit {
  const IndexedEventDoc* doc = nullptr;
  uint32_t match_count = 0;
};

class SessionQueryEngine {
public:
  SessionQueryEngine(std::shared_ptr<compat::SessionStore> store,
                     std::shared_ptr<agent::SessionManager> smgr, const nlohmann::json& cfg)
      : store_(std::move(store)), smgr_(std::move(smgr)) { updateConfig(cfg); }

  void updateConfig(const nlohmann::json& cfg) {
    max_results_.store(std::clamp(llm::jsonIntOr(cfg, "max_results", 100), 1, 500), std::memory_order_relaxed);
    timeout_ms_.store(std::clamp<int64_t>(llm::jsonInt64Or(cfg, "search_timeout_ms", 30000), 1000, 300000), std::memory_order_relaxed);
  }
  int maxResults() const noexcept { return max_results_.load(std::memory_order_relaxed); }
  int64_t timeoutMs() const noexcept { return timeout_ms_.load(std::memory_order_relaxed); }

  // 严格按调用方工作区列举已授权会话；工作区为空时直接返回 SESSION_NOT_AUTHORIZED，杜绝跨区越权
  Result<std::vector<AuthorizedSessionRecord>> listAuthorized(
      std::string_view workspace_root, std::unordered_set<std::string>* parents_with_outside_child = nullptr) const {
    const std::string ws_key = normalizePathKey(trimAscii(workspace_root));
    if (ws_key.empty()) return Error::make(ErrorDomain::Sandbox, "SESSION_NOT_AUTHORIZED", "SESSION_NOT_AUTHORIZED: Caller session has no authorized workspace");
    if (!store_) return Error::make(ErrorDomain::Internal, "NO_STORE", "SessionStore unavailable");
    auto summaries = store_->listSessions();
    if (!summaries) return summaries.error();
    std::vector<AuthorizedSessionRecord> out;
    auto smgr = smgr_.lock();
    for (const auto& s : summaries.value()) {
      const std::string sess_ws = normalizePathKey(trimAscii(s.header.cwd.value_or(std::string{})));
      if (sess_ws.empty() || sess_ws != ws_key) {
        if (parents_with_outside_child && s.header.parent_session && !s.header.parent_session->empty()) parents_with_outside_child->insert(*s.header.parent_session);
        continue;
      }
      out.push_back({s.header, s.title.empty() ? store_->readTitlePreview(s.log_path, 80) : s.title,
                     s.log_path, smgr && smgr->findLiveSession(s.header.id) != nullptr, true});
    }
    return out;
  }
  // 直接按 session_id 定向定位单会话并校验工作区授权边界，避免全盘列举所有会话
  Result<AuthorizedSessionRecord> findAuthorizedRecord(std::string_view target_id, std::string_view workspace_root) const {
    const std::string ws_key = normalizePathKey(trimAscii(workspace_root));
    if (ws_key.empty()) {
      return Error::make(ErrorDomain::Sandbox, "SESSION_NOT_AUTHORIZED",
                         "SESSION_NOT_AUTHORIZED: Caller session has no authorized workspace");
    }
    if (!store_) return Error::make(ErrorDomain::Internal, "NO_STORE", "SessionStore unavailable");
    auto summary = store_->findSessionById(target_id);
    if (!summary.has_value()) {
      return Error::make(ErrorDomain::Sandbox, "SESSION_NOT_AUTHORIZED",
                         "SESSION_NOT_AUTHORIZED: Session not found in caller workspace: " + std::string(target_id));
    }
    const std::string sess_ws = normalizePathKey(trimAscii(summary->header.cwd.value_or(std::string{})));
    if (sess_ws.empty() || sess_ws != ws_key) {
      return Error::make(ErrorDomain::Sandbox, "SESSION_NOT_AUTHORIZED",
                         "SESSION_NOT_AUTHORIZED: Session not found in caller workspace: " + std::string(target_id));
    }
    auto smgr = smgr_.lock();
    std::string title = summary->title.empty() ? store_->readTitlePreview(summary->log_path, 80) : summary->title;
    return AuthorizedSessionRecord{std::move(summary->header), std::move(title), std::move(summary->log_path),
                                   smgr && smgr->findLiveSession(target_id) != nullptr, true};
  }
  Result<std::vector<compat::SessionEvent>> loadEventsForRecord(const AuthorizedSessionRecord& rec) const {
    if (auto smgr = smgr_.lock()) {
      if (auto live = smgr->findLiveSession(rec.header.id)) return live->tryEventsSnapshot();
    }
    auto loaded = store_->readSession(rec.log_path);
    if (!loaded) return loaded.error();
    return std::move(loaded.value().events);
  }
  Result<std::vector<compat::SessionEvent>> loadAuthorizedEvents(std::string_view target_id, std::string_view workspace_root) const {
    auto rec_res = findAuthorizedRecord(target_id, workspace_root);
    if (!rec_res) return rec_res.error();
    return loadEventsForRecord(rec_res.value());
  }

  // 清理指定会话对应的倒排索引缓存项（会话销毁时调用）
  void evictSession(std::string_view session_id) const {
    if (session_id.empty()) return;
    std::scoped_lock lk(index_mu_);
    for (auto it = index_cache_.begin(); it != index_cache_.end();) {
      if (it->second.session_id == session_id || it->first == session_id) {
        subtractCachedBytesLocked(it->second.approx_bytes);
        index_lru_.erase(it->second.lru_it);
        it = index_cache_.erase(it);
      } else {
        ++it;
      }
    }
  }

  // 增量倒排索引 LRU 缓存（上限 128 会话且总内存预算 64 MiB）：按 mtime + file_size + 活跃态校验复用
  Result<std::shared_ptr<const IndexedSession>> getOrBuildIndex(const AuthorizedSessionRecord& rec) const {
    std::shared_ptr<agent::AgentLoop> live;
    bool file_missing = false;
    SessionCacheStamp stamp = computeCacheStamp(rec, live, file_missing);
    const std::string cache_key = rec.log_path.empty()
                                      ? rec.header.id
                                      : normalizePathKey(utf::wideToUtf8(rec.log_path.wstring()));
    if (!live && file_missing) {
      evictCacheKey(cache_key);
      return Error::make(ErrorDomain::Io, "SESSION_FILE_NOT_FOUND",
                         "Session log file does not exist: " + rec.header.id);
    }
    {
      std::scoped_lock lk(index_mu_);
      if (auto it = index_cache_.find(cache_key); it != index_cache_.end() && it->second.index->stamp == stamp) {
        index_lru_.splice(index_lru_.begin(), index_lru_, it->second.lru_it);
        return it->second.index;
      }
    }

    auto loaded = live ? live->tryEventsSnapshot() : loadEventsForRecord(rec);
    if (!loaded) {
      evictCacheKey(cache_key);
      return loaded.error();
    }
    const auto& events = loaded.value();
    if (live) stamp.live_event_count = events.size();

    auto built = std::make_shared<IndexedSession>();
    built->stamp = stamp;
    built->title = rec.title.empty() ? agent::extractSessionTitle(events, 80) : rec.title;
    for (auto it = events.rbegin(); it != events.rend(); ++it) {
      if (it->type == "step/end") break;
      if (it->type == "step/start") { built->open_step_cutoff_seq = it->seq; break; }
    }

    std::unordered_set<uint64_t> active_seqs;
    for (const auto& n : agent::buildSurfaceNodes(events)) active_seqs.insert(n.seq);

    std::unordered_map<std::string, uint32_t> doc_tf;
    size_t approx_bytes = sizeof(IndexedSession) + built->title.size();
    for (const auto& ev : events) {
      std::string txt = extractSearchableEventText(ev);
      if (txt.empty()) continue;
      // 限制单条索引事件文本上限为 64 KiB，防止超大工具输出撑爆内存索引
      if (txt.size() > kMaxIndexedDocBytes) {
        txt = utf::capUtf8Prefix(txt, kMaxIndexedDocBytes);
      }
      const uint32_t doc_idx = static_cast<uint32_t>(built->docs.size());
      const size_t doc_len = txt.size();
      std::string surf = classifyEventSurface(ev, active_seqs);
      doc_tf.clear();
      tokenizeSearchText(txt, false, [&](std::string_view tok) { ++doc_tf[std::string(tok)]; });
      for (const auto& [tok, tf] : doc_tf) built->postings[tok].push_back({doc_idx, tf});
      approx_bytes += sizeof(IndexedEventDoc) + ev.type.size() + surf.size() + txt.size();
      built->docs.push_back({ev.seq, ev.time_ms, ev.type, std::move(surf), std::move(txt), doc_len});
    }
    for (const auto& [tok, plist] : built->postings) {
      approx_bytes += sizeof(std::string) + tok.size() + 64u + plist.size() * sizeof(PostingEntry);
    }
    built->approx_bytes = approx_bytes;

    {
      std::scoped_lock lk(index_mu_);
      if (auto it = index_cache_.find(cache_key); it != index_cache_.end()) {
        subtractCachedBytesLocked(it->second.approx_bytes);
        index_lru_.erase(it->second.lru_it);
        index_cache_.erase(it);
      }
      if (approx_bytes <= kMaxCachedIndexBytes) {
        while (!index_lru_.empty() &&
               (index_cache_.size() >= kMaxCachedSessions || total_cached_bytes_ + approx_bytes > kMaxCachedIndexBytes)) {
          const std::string& victim_key = index_lru_.back();
          if (auto vit = index_cache_.find(victim_key); vit != index_cache_.end()) {
            subtractCachedBytesLocked(vit->second.approx_bytes);
            index_cache_.erase(vit);
          }
          index_lru_.pop_back();
        }
        index_lru_.push_front(cache_key);
        index_cache_.emplace(cache_key, CachedIndexEntry{rec.header.id, built, approx_bytes, index_lru_.begin()});
        total_cached_bytes_ += approx_bytes;
      }
    }
    return std::shared_ptr<const IndexedSession>(std::move(built));
  }

  // 在单会话倒排索引上检索并按 match_count DESC, doc_len ASC, time DESC, seq DESC 排序
  static std::vector<ScoredEventHit> searchSessionIndex(const IndexedSession& idx,
                                                        std::string_view query,
                                                        const std::vector<std::string>& query_tokens,
                                                        const EventFilterSpec& ef,
                                                        uint64_t cutoff_seq = UINT64_MAX) {
    auto passFilter = [&](const IndexedEventDoc& d) {
      return d.seq < cutoff_seq && ef.matchesFields(d.seq, d.time_ms, d.type, d.surface);
    };
    std::vector<ScoredEventHit> hits;

    // 1) 多词元倒排链表有序求交并累计词频总和
    if (!query_tokens.empty()) {
      std::vector<const std::vector<PostingEntry>*> lists;
      lists.reserve(query_tokens.size());
      bool all_present = true;
      for (const auto& tok : query_tokens) {
        auto it = idx.postings.find(tok);
        if (it == idx.postings.end() || it->second.empty()) { all_present = false; break; }
        lists.push_back(&it->second);
      }
      if (all_present) {
        std::sort(lists.begin(), lists.end(),
                  [](const auto* a, const auto* b) { return a->size() < b->size(); });
        std::vector<std::pair<uint32_t, uint32_t>> cur, next;
        cur.reserve(lists[0]->size());
        for (const auto& pe : *lists[0]) {
          if (passFilter(idx.docs[pe.doc_idx])) cur.emplace_back(pe.doc_idx, pe.tf);
        }
        for (size_t li = 1; li < lists.size() && !cur.empty(); ++li) {
          const auto& pl = *lists[li];
          next.clear();
          size_t i = 0, j = 0;
          while (i < cur.size() && j < pl.size()) {
            if (cur[i].first == pl[j].doc_idx) {
              next.emplace_back(cur[i].first, cur[i].second + pl[j].tf);
              ++i; ++j;
            } else if (cur[i].first < pl[j].doc_idx) {
              ++i;
            } else {
              ++j;
            }
          }
          cur.swap(next);
        }
        hits.reserve(cur.size());
        for (const auto& [doc_idx, tf_sum] : cur) hits.push_back({&idx.docs[doc_idx], tf_sum});
      }
    }

    // 2) 若无词元匹配（如纯符号或英文子串片段），回退不区分大小写子串统计
    if (hits.empty()) {
      for (const auto& d : idx.docs) {
        if (!passFilter(d)) continue;
        if (const uint32_t cnt = countCaseInsensitiveOccurrences(d.text, query); cnt > 0) {
          hits.push_back({&d, cnt});
        }
      }
    }

    std::sort(hits.begin(), hits.end(), [](const ScoredEventHit& a, const ScoredEventHit& b) {
      if (a.match_count != b.match_count) return a.match_count > b.match_count;
      if (a.doc->doc_len != b.doc->doc_len) return a.doc->doc_len < b.doc->doc_len;
      if (a.doc->time_ms != b.doc->time_ms) return a.doc->time_ms > b.doc->time_ms;
      return a.doc->seq > b.doc->seq;
    });
    return hits;
  }

  static std::string classifyEventSurface(const compat::SessionEvent& ev, const std::unordered_set<uint64_t>& active) {
    return std::holds_alternative<std::monostate>(ev.surface_op) ? "log-only" : (active.contains(ev.seq) ? "current" : "shadowed");
  }
  // 按事件字段白名单提取可检索语义文本，显式排除推理过程与未知事件 JSON
  static std::string extractSearchableEventText(const compat::SessionEvent& ev) {
    if (!ev.data.is_object()) return {};
    std::string out;
    auto push = [&](std::string_view raw) { if (const std::string c = trimAscii(raw); !c.empty()) { if (!out.empty()) out.push_back('\n'); out += c; } };
    auto pushKey = [&](const nlohmann::json& o, const char* k) { if (o.is_object() && o.contains(k) && o[k].is_string()) push(o[k].get_ref<const std::string&>()); };
    auto pushContent = [&](const nlohmann::json& o) {
      if (!o.is_object() || !o.contains("content") || !o["content"].is_array()) return;
      for (const auto& b : o["content"]) {
        if (!b.is_object() || !b.contains("type") || !b["type"].is_string()) continue;
        const std::string& bt = b["type"].get_ref<const std::string&>();
        if (bt == "text") pushKey(b, "text");
        else if (bt == "tool-call") { pushKey(b, "name"); pushKey(b, "arguments"); }
      }
    };
    if (ev.type == "user/message") pushContent(ev.data);
    else if (ev.type == "assistant/message" && ev.data.contains("message")) pushContent(ev.data["message"]);
    else if (ev.type == "tool/call") { pushKey(ev.data, "name"); pushKey(ev.data, "arguments"); }
    else if (ev.type == "tool/result") {
      if (ev.data.contains("message")) pushContent(ev.data["message"]);
      if (ev.data.contains("error") && ev.data["error"].is_object()) {
        const bool had = !out.empty();
        pushKey(ev.data["error"], "name"); pushKey(ev.data["error"], "code"); pushKey(ev.data["error"], "message");
        if (!had) pushKey(ev.data["error"], "reason");
      }
    } else if (ev.type == "todo/write" && ev.data.contains("todos") && ev.data["todos"].is_array()) {
      for (const auto& t : ev.data["todos"]) { pushKey(t, "status"); pushKey(t, "content"); }
    } else if (ev.type == "turn/end" && ev.data.contains("reason") && ev.data["reason"].is_object()) {
      const auto& r = ev.data["reason"];
      const std::string kind = llm::jsonStrOr(r, "kind");
      if (kind == "error") { push("error"); if (r.contains("error")) pushKey(r["error"], "message"); }
      else if (kind == "aborted" || kind == "max-tokens" || kind == "interrupted") push(kind);
    }
    return out;
  }

private:
  static constexpr size_t kMaxCachedSessions = 128;
  static constexpr size_t kMaxCachedIndexBytes = 64u * 1024u * 1024u;
  static constexpr size_t kMaxIndexedDocBytes = 64u * 1024u;

  struct CachedIndexEntry {
    std::string session_id;
    std::shared_ptr<const IndexedSession> index;
    size_t approx_bytes = 0;
    std::list<std::string>::iterator lru_it;
  };

  void subtractCachedBytesLocked(size_t bytes) const noexcept {
    total_cached_bytes_ = (total_cached_bytes_ > bytes) ? (total_cached_bytes_ - bytes) : 0;
  }

  void evictCacheKey(const std::string& cache_key) const {
    std::scoped_lock lk(index_mu_);
    if (auto it = index_cache_.find(cache_key); it != index_cache_.end()) {
      subtractCachedBytesLocked(it->second.approx_bytes);
      index_lru_.erase(it->second.lru_it);
      index_cache_.erase(it);
    }
  }

  SessionCacheStamp computeCacheStamp(const AuthorizedSessionRecord& rec,
                                      std::shared_ptr<agent::AgentLoop>& out_live,
                                      bool& out_file_missing) const {
    SessionCacheStamp st;
    out_file_missing = false;
    if (!rec.log_path.empty()) {
      const auto native_p = compat::toNativeLongPath(rec.log_path);
      std::error_code ec;
      if (!std::filesystem::exists(native_p, ec) || ec) {
        out_file_missing = true;
      } else {
        if (const auto ft = std::filesystem::last_write_time(native_p, ec); !ec) {
          st.mtime_ns = static_cast<int64_t>(ft.time_since_epoch().count());
        }
        ec.clear();
        if (const auto fsz = std::filesystem::file_size(native_p, ec); !ec) {
          st.file_size = static_cast<uint64_t>(fsz);
        }
      }
    }
    if (auto smgr = smgr_.lock()) {
      if (auto live = smgr->findLiveSession(rec.header.id)) {
        st.is_live = true;
        st.live_event_count = live->eventCount();
        st.live_next_seq = live->nextSeq();
        out_live = std::move(live);
      }
    }
    return st;
  }

  std::shared_ptr<compat::SessionStore> store_;
  std::weak_ptr<agent::SessionManager> smgr_;
  std::atomic<int> max_results_{100};
  std::atomic<int64_t> timeout_ms_{30000};
  mutable std::mutex index_mu_;
  mutable std::list<std::string> index_lru_;
  mutable std::unordered_map<std::string, CachedIndexEntry> index_cache_;
  mutable size_t total_cached_bytes_ = 0;
};

bool parseEventFilter(const nlohmann::json& args, bool prefixed, EventFilterSpec& f, std::string& err) {
  static const std::unordered_set<std::string> kSurfaces = {"current", "shadowed", "log-only"};
  std::optional<int64_t> sf, st;
  if (!parseNonNegInt(args, prefixed ? "event_seq_from" : "seq_from", false, sf, err) ||
      !parseNonNegInt(args, prefixed ? "event_seq_to" : "seq_to", false, st, err)) return false;
  if (sf) f.seq_from = static_cast<uint64_t>(*sf);
  if (st) f.seq_to = static_cast<uint64_t>(*st);
  if (f.seq_from && f.seq_to && *f.seq_from > *f.seq_to) { err = "seq_from must be <= seq_to"; return false; }
  if (!parseIsoRange(args, prefixed ? "event_time_from" : "time_from", prefixed ? "event_time_to" : "time_to",
                     f.time_from, f.time_to, err)) return false;
  bool sup = false;
  return parseNonEmptySet(args, "event_types", f.types, sup, err) &&
         parseNonEmptySet(args, prefixed ? "event_surfaces" : "surfaces", f.surfaces, sup, err, &kSurfaces);
}

class SessionQueryTool final : public agent::ITool {
public:
  enum class Op : uint8_t { Search, EventSearch, Trace, EventTrace, EventRead };
  SessionQueryTool(std::shared_ptr<SessionQueryEngine> eng, Op op,
                   std::shared_ptr<compat::SessionSearchService> search_service = nullptr)
      : eng_(std::move(eng)), search_service_(std::move(search_service)), op_(op) {}

  bool isMutating() const noexcept override { return false; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return (op_ == Op::Search || op_ == Op::EventSearch) ? eng_->timeoutMs() : 0; }
  std::string promptGuidance() const override { return op_ == Op::Search ? kSessionQueryGuidance : std::string{}; }

  llm::ToolSchema schema() const override {
    auto obj = [](nlohmann::json props, nlohmann::json req = nlohmann::json::array()) {
      nlohmann::json s = {{"type", "object"}, {"properties", std::move(props)}};
      if (!req.empty()) s["required"] = std::move(req);
      return s;
    };
    const nlohmann::json str_arr = {{"type", "array"}, {"items", {{"type", "string"}}}};
    const nlohmann::json fields_arr = {{"type", "array"}, {"items", {{"type", "string"}, {"enum", {"title", "prompt", "response", "thinking", "tool-call", "tool-result"}}}}};
    switch (op_) {
      case Op::Search:
        return {"session_search", "Search titles, prompts, responses, thinking, and tool activity of prior sessions in the caller workspace and return one representative match per session.",
                obj({{"query", {{"type", "string"}}},
                     {"session_ids", str_arr},
                     {"created_at_from", {{"type", "string"}}},
                     {"created_at_to", {{"type", "string"}}},
                     {"parent_session_ids", str_arr},
                     {"include_root_sessions", {{"type", "boolean"}}},
                     {"fields", fields_arr},
                     {"event_seq_from", {{"type", "integer"}}},
                     {"event_seq_to", {{"type", "integer"}}},
                     {"event_time_from", {{"type", "string"}}},
                     {"event_time_to", {{"type", "string"}}}}, {"query"})};
      case Op::EventSearch:
        return {"session_event_search", "Search titles, prompts, responses, thinking, and tool activity in one authorized session; the current session excludes the step performing this call.",
                obj({{"session_id", {{"type", "string"}}},
                     {"query", {{"type", "string"}}},
                     {"fields", fields_arr},
                     {"seq_from", {{"type", "integer"}}},
                     {"seq_to", {{"type", "integer"}}},
                     {"time_from", {{"type", "string"}}},
                     {"time_to", {{"type", "string"}}}}, {"query"})};
      case Op::Trace:
        return {"session_trace", "Read the authorized session lineage around one session.", obj({{"session_id", {{"type", "string"}}}})};
      case Op::EventTrace:
        return {"session_event_trace", "Read direct replacements and sourceEventSeqs citations for one event.",
                obj({{"session_id", {{"type", "string"}}}, {"seq", {{"type", "integer"}}}}, {"seq"})};
      case Op::EventRead:
        return {"session_event_read", "Read one full unabridged event and optional neighboring event summaries.",
                obj({{"session_id", {{"type", "string"}}}, {"seq", {{"type", "integer"}}},
                     {"before", {{"type", "integer"}}}, {"after", {{"type", "integer"}}}}, {"seq"})};
    }
    return {};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto fail = [](std::string m) { return agent::ToolResult{std::move(m), true, std::nullopt}; };
    if (normalizePathKey(trimAscii(ctx.workspace_root)).empty()) return fail("SESSION_NOT_AUTHORIZED: Caller session has no authorized workspace");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eng_->timeoutMs());
    std::string target_sid = ctx.session_id, err;
    if (args.contains("session_id") && !args["session_id"].is_null()) {
      if (!args["session_id"].is_string()) return fail("session_id must be a string");
      target_sid = args["session_id"].get<std::string>();
      if (target_sid.find('\0') != std::string::npos) return fail("session_id must not contain NUL");
    }
    auto makeActiveSet = [](const std::vector<compat::SessionEvent>& evs) {
      std::unordered_set<uint64_t> s;
      for (const auto& n : agent::buildSurfaceNodes(evs)) s.insert(n.seq);
      return s;
    };

    switch (op_) {
      case Op::Search: {
        std::string query;
        std::optional<std::vector<compat::SessionSearchField>> fields;
        std::optional<int64_t> c_from, c_to, seq_from, seq_to, time_from, time_to;
        std::unordered_set<std::string> sids, parents;
        bool has_sids = false, has_parents = false;
        if (!parseSearchQuery(args, query, err) || !parseFieldList(args, fields, err) ||
            !parseIsoRange(args, "created_at_from", "created_at_to", c_from, c_to, err) ||
            !parseIsoRange(args, "event_time_from", "event_time_to", time_from, time_to, err) ||
            !parseNonNegInt(args, "event_seq_from", false, seq_from, err) ||
            !parseNonNegInt(args, "event_seq_to", false, seq_to, err) ||
            !parseNonEmptySet(args, "session_ids", sids, has_sids, err) ||
            !parseNonEmptySet(args, "parent_session_ids", parents, has_parents, err)) return fail(std::move(err));
        if (seq_from && seq_to && *seq_from > *seq_to) return fail("event_seq_from must be <= event_seq_to");
        if (!search_service_) return fail("SESSION_SEARCH_DISABLED: session search is unavailable in this deployment");
        const auto caps = search_service_->capabilities();
        if (!caps.enabled) return fail("SESSION_SEARCH_DISABLED: session search is unavailable in this deployment");
        std::optional<std::vector<compat::SessionSearchField>> effective_fields;
        if (!filterIndexedFields(*search_service_, fields, effective_fields, err)) return fail(std::move(err));
        auto list_res = eng_->listAuthorized(ctx.workspace_root);
        if (!list_res) return fail(list_res.error().message);
        std::unordered_set<std::string> auth_ids;
        std::vector<std::string> include_ids;
        for (const auto& r : list_res.value()) {
          auth_ids.insert(r.header.id);
          // 即使显式传入 session_ids 包含当前会话，也始终强制排除自身。
          if (r.header.id == ctx.session_id || (has_sids && !sids.contains(r.header.id))) continue;
          include_ids.push_back(r.header.id);
        }
        compat::SessionSearchQuery request;
        request.query = query;
        request.fields = effective_fields;
        request.include_session_ids = std::move(include_ids);
        request.exclude_session_ids = std::vector<std::string>{ctx.session_id};
        request.limit = std::min<int64_t>(eng_->maxResults(), caps.max_limit);
        if (c_from || c_to) request.created_at = compat::SessionSearchNumberRange{c_from, c_to};
        if (time_from || time_to) request.event_time = compat::SessionSearchNumberRange{time_from, time_to};
        if (seq_from || seq_to) request.event_seq = compat::SessionSearchNumberRange{seq_from, seq_to};
        const bool inc_roots = llm::jsonBoolOr(args, "include_root_sessions", false);
        if (has_parents || inc_roots) {
          std::vector<std::optional<std::string>> allowed_parents;
          if (has_parents) {
            for (const auto& pid : parents) if (auth_ids.contains(pid)) allowed_parents.push_back(pid);
          }
          if (inc_roots) allowed_parents.push_back(std::nullopt);
          request.parent_sessions = std::move(allowed_parents);
        }
        if (ctx.stop.stop_requested()) return fail("session_search timed out");
        if (std::chrono::steady_clock::now() > deadline) return fail("session_search timed out");
        compat::SessionSearchOptions options;
        options.stop = ctx.stop;
        // 内存 provider 无后台构建线程：按 upstream 客户端方式以 continuation 继续切片直到覆盖 settled/failed。
        compat::SessionSearchResult final_result;
        bool continuation = false;
        for (;;) {
          options.continuation = continuation;
          auto attempt = search_service_->search(request, options);
          if (!attempt) return fail(attempt.error().code + ": " + attempt.error().message);
          final_result = std::move(attempt.value());
          if (final_result.complete) break;
          if (!final_result.progress.has_value() ||
              final_result.progress->state != compat::SessionSearchProgress::State::Indexing) break;
          if (ctx.stop.stop_requested() || std::chrono::steady_clock::now() > deadline) {
            return fail("session_search timed out");
          }
          continuation = true;
        }
        nlohmann::json hits = nlohmann::json::array();
        for (const auto& item : final_result.items) {
          nlohmann::json hit = {{"sessionId", item.session_id}, {"createdAt", item.created_at},
                                {"field", compat::sessionSearchFieldName(item.match.field)},
                                {"time", item.match.time}, {"snippet", item.match.snippet}};
          if (item.title.has_value()) hit["title"] = *item.title;
          if (item.cwd.has_value()) hit["cwd"] = *item.cwd;
          if (item.parent_session.has_value()) hit["parentSession"] = *item.parent_session;
          if (item.match.seq.has_value()) hit["seq"] = *item.match.seq;
          nlohmann::json highlights = nlohmann::json::array();
          for (const auto& span : item.match.highlights) {
            highlights.push_back({{"start", span.start}, {"end", span.end}});
          }
          hit["highlights"] = std::move(highlights);
          hits.push_back(std::move(hit));
        }
        return {formatSessionSearchText(final_result, auth_ids), false,
                nlohmann::json{{"query", query}, {"hits", std::move(hits)}}};
      }
      case Op::EventSearch: {
        std::string query;
        std::optional<std::vector<compat::SessionSearchField>> fields;
        std::optional<int64_t> seq_from, seq_to, time_from, time_to;
        if (!parseSearchQuery(args, query, err) || !parseFieldList(args, fields, err) ||
            !parseNonNegInt(args, "seq_from", false, seq_from, err) ||
            !parseNonNegInt(args, "seq_to", false, seq_to, err) ||
            !parseIsoRange(args, "time_from", "time_to", time_from, time_to, err)) return fail(std::move(err));
        if (seq_from && seq_to && *seq_from > *seq_to) return fail("seq_from must be <= seq_to");
        if (!search_service_) return fail("SESSION_SEARCH_DISABLED: session search is unavailable in this deployment");
        const auto caps = search_service_->capabilities();
        if (!caps.enabled) return fail("SESSION_SEARCH_DISABLED: session search is unavailable in this deployment");
        std::optional<std::vector<compat::SessionSearchField>> effective_fields;
        if (!filterIndexedFields(*search_service_, fields, effective_fields, err)) return fail(std::move(err));
        auto rec_res = eng_->findAuthorizedRecord(target_sid, ctx.workspace_root);
        if (!rec_res) return fail(rec_res.error().message);
        const std::string title = rec_res.value().title;
        auto empty_event_result = [&]() {
          compat::SessionSearchWithinResult empty;
          empty.session_id = target_sid;
          empty.has_more = false;
          empty.complete = true;
          return formatEventSearchText(target_sid, title, empty);
        };
        if (target_sid == ctx.session_id) {
          auto loaded = eng_->loadEventsForRecord(rec_res.value());
          if (!loaded) return fail(loaded.error().message);
          uint64_t cutoff_seq = UINT64_MAX;
          for (auto it = loaded.value().rbegin(); it != loaded.value().rend(); ++it) {
            if (it->type == "step/end") break;
            if (it->type == "step/start") { cutoff_seq = it->seq; break; }
          }
          if (cutoff_seq == 0) return {empty_event_result(), false, std::nullopt};
          if (cutoff_seq != UINT64_MAX) {
            const int64_t cap = static_cast<int64_t>(cutoff_seq - 1);
            if (!seq_to.has_value() || *seq_to > cap) seq_to = cap;
            if (seq_from && seq_from > seq_to) return {empty_event_result(), false, std::nullopt};
          }
        }
        compat::SessionSearchWithinQuery request;
        request.session_id = target_sid;
        request.query = query;
        request.fields = effective_fields;
        request.limit = std::min<int64_t>(eng_->maxResults(), caps.max_limit);
        if (seq_from || seq_to) request.seq = compat::SessionSearchNumberRange{seq_from, seq_to};
        if (time_from || time_to) request.time = compat::SessionSearchNumberRange{time_from, time_to};
        if (std::chrono::steady_clock::now() > deadline) return fail("session_event_search timed out");
        compat::SessionSearchOptions options;
        options.stop = ctx.stop;
        auto result = search_service_->searchSession(request, options);
        if (!result) return fail(result.error().code + ": " + result.error().message);
        if (std::chrono::steady_clock::now() > deadline) return fail("session_event_search timed out");
        return {formatEventSearchText(target_sid, title, result.value()), false, std::nullopt};
      }
      case Op::Trace: {
        std::unordered_set<std::string> has_outside_child;
        auto list_res = eng_->listAuthorized(ctx.workspace_root, &has_outside_child);
        if (!list_res) return fail(list_res.error().message);
        std::unordered_map<std::string, AuthorizedSessionRecord> by_id;
        for (const auto& r : list_res.value()) by_id[r.header.id] = r;
        auto cur_it = by_id.find(target_sid);
        if (cur_it == by_id.end()) return fail("SESSION_NOT_AUTHORIZED: Session not found in caller workspace: " + target_sid);
        // 遇跨工作区或不可达祖先立即截断，绝不输出跨区会话 ID
        std::vector<const AuthorizedSessionRecord*> ancestors;
        bool anc_boundary = false;
        std::unordered_set<std::string> seen{target_sid};
        for (std::string p = cur_it->second.header.parent_session.value_or(std::string{}); !p.empty() && seen.insert(p).second;) {
          auto pit = by_id.find(p);
          if (pit == by_id.end()) { anc_boundary = true; break; }
          ancestors.push_back(&pit->second);
          p = pit->second.header.parent_session.value_or(std::string{});
        }
        std::ostringstream ss;
        ss << "# Session Lineage for " << target_sid << "\nTitle: " << cur_it->second.title
           << "\nCreated: " << compat::formatIso8601Utc(cur_it->second.header.created_at_ms)
           << " | Origin: " << cur_it->second.header.origin.value_or("root") << "\n\n## Ancestors\n";
        if (ancestors.empty() && !anc_boundary) ss << "(none - root session)\n";
        for (const auto* a : ancestors) ss << "- " << a->header.id << " (" << a->title << ")\n";
        if (anc_boundary) ss << "- [outside workspace boundary]\n";
        ss << "\n## Direct & Transitive Descendants\n";
        // O(S) 预建父子邻接表，避免递归遍历每个节点时线性扫描全部会话
        std::unordered_map<std::string, std::vector<const AuthorizedSessionRecord*>> children_by_parent;
        children_by_parent.reserve(by_id.size());
        for (const auto& [cid, crec] : by_id) {
          if (crec.header.parent_session && !crec.header.parent_session->empty()) {
            children_by_parent[*crec.header.parent_session].push_back(&crec);
          }
        }
        int desc_cnt = 0;
        auto walk = [&](auto&& self, const std::string& pid, int depth) -> void {
          if (auto cit = children_by_parent.find(pid); cit != children_by_parent.end()) {
            for (const auto* crec : cit->second) {
              if (seen.insert(crec->header.id).second) {
                ++desc_cnt;
                ss << std::string(static_cast<size_t>(depth * 2), ' ') << "- " << crec->header.id << " ["
                   << crec->header.origin.value_or("fork") << "] " << crec->title << "\n";
                self(self, crec->header.id, depth + 1);
              }
            }
          }
          if (has_outside_child.contains(pid)) {
            ++desc_cnt;
            ss << std::string(static_cast<size_t>(depth * 2), ' ') << "- [outside workspace boundary]\n";
          }
        };
        walk(walk, target_sid, 0);
        if (desc_cnt == 0) ss << "(none)\n";
        return {ss.str(), false, std::nullopt};
      }
      case Op::EventTrace:
      case Op::EventRead: {
        std::optional<int64_t> seq_opt, before_opt, after_opt;
        if (!parseNonNegInt(args, "seq", true, seq_opt, err)) return fail(std::move(err));
        if (op_ == Op::EventRead && (!parseNonNegInt(args, "before", false, before_opt, err) ||
                                     !parseNonNegInt(args, "after", false, after_opt, err))) return fail(std::move(err));
        const uint64_t target_seq = static_cast<uint64_t>(*seq_opt);
        auto loaded = eng_->loadAuthorizedEvents(target_sid, ctx.workspace_root);
        if (!loaded) return fail(loaded.error().message);
        const auto& events = loaded.value();
        size_t hit_idx = events.size();
        for (size_t i = 0; i < events.size(); ++i) if (events[i].seq == target_seq) { hit_idx = i; break; }
        if (hit_idx == events.size()) return fail("Event seq " + std::to_string(target_seq) + " not found");
        const auto active_seqs = makeActiveSet(events);
        const auto& ev = events[hit_idx];
        std::ostringstream ss;
        if (op_ == Op::EventTrace) {
          ss << "# Event Trace: " << target_sid << " #" << target_seq << "\nType: " << ev.type
             << " | Surface: " << SessionQueryEngine::classifyEventSurface(ev, active_seqs)
             << " | Time: " << compat::formatIso8601Utc(ev.time_ms) << "\n";
          if (const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op)) ss << "Replaces surface range: [" << rep->start_seq << " .. " << rep->end_seq << "]\n";
          if (!ev.source_event_seqs.empty()) { ss << "Cites sourceEventSeqs:"; for (uint64_t s : ev.source_event_seqs) ss << " #" << s; ss << "\n"; }
          ss << "\n## Downstream Replacements & Citations\n";
          int rels = 0;
          for (const auto& cur : events) {
            if (cur.seq <= target_seq) continue;
            const bool cites = std::find(cur.source_event_seqs.begin(), cur.source_event_seqs.end(), target_seq) != cur.source_event_seqs.end();
            const auto* rep = std::get_if<compat::SurfaceReplace>(&cur.surface_op);
            if (const bool replaces = rep && target_seq >= rep->start_seq && target_seq <= rep->end_seq; cites || replaces) {
              ++rels; ss << "- #" << cur.seq << " [" << cur.type << "] " << (replaces ? "replaces target on surface" : "cites target in sourceEventSeqs") << "\n";
            }
          }
          if (rels == 0) ss << "(none)\n";
          return {ss.str(), false, std::nullopt};
        }
        const size_t before = static_cast<size_t>(std::min<int64_t>(before_opt.value_or(0), 50));
        const size_t after = static_cast<size_t>(std::min<int64_t>(after_opt.value_or(0), 50));
        auto dumpBrief = [&](size_t i) {
          const std::string t = normalizeWhitespaceLine(SessionQueryEngine::extractSearchableEventText(events[i]));
          ss << "- #" << events[i].seq << " [" << events[i].type << " | " << SessionQueryEngine::classifyEventSurface(events[i], active_seqs) << "] "
             << (t.empty() ? "(no semantic text)" : utf::truncateUtf8Safe(t, 140, "…")) << "\n";
        };
        if (before > 0 && hit_idx > 0) { ss << "## Preceding Events\n"; for (size_t i = hit_idx > before ? (hit_idx - before) : 0; i < hit_idx; ++i) dumpBrief(i); ss << "\n"; }
        ss << "## Event #" << ev.seq << " (" << ev.type << ")\nTime: " << compat::formatIso8601Utc(ev.time_ms)
           << " | Surface: " << SessionQueryEngine::classifyEventSurface(ev, active_seqs) << "\n```json\n" << ev.data.dump(2) << "\n```\n";
        if (after > 0 && hit_idx + 1 < events.size()) { ss << "\n## Following Events\n"; for (size_t i = hit_idx + 1, end = std::min(events.size(), hit_idx + 1 + after); i < end; ++i) dumpBrief(i); }
        return {ss.str(), false, std::nullopt};
      }
    }
    return {};
  }

private:
  std::shared_ptr<SessionQueryEngine> eng_;
  std::shared_ptr<compat::SessionSearchService> search_service_;
  Op op_;
};

class SessionSearchPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override { if (eng_) eng_->updateConfig(new_config); return true; }
  Result<void> activate(PluginContext& ctx) override {
    eng_ = std::make_shared<SessionQueryEngine>(ctx.sessionStorePtr(), ctx.sessionManagerPtr(), ctx.config());
    auto eng = eng_;
    ctx.on<agent::SessionDisposedNotice>([eng](const agent::SessionDisposedNotice& ev) {
      eng->evictSession(ev.session_id);
    });
    auto search_service = compat::sessionSearchServiceForStore(ctx.sessionStorePtr());
    for (auto op : {SessionQueryTool::Op::Search, SessionQueryTool::Op::EventSearch,
                    SessionQueryTool::Op::Trace, SessionQueryTool::Op::EventTrace, SessionQueryTool::Op::EventRead}) {
      ctx.registerTool(std::make_shared<SessionQueryTool>(eng_, op, search_service));
    }
    return Result<void>::success();
  }
private:
  std::shared_ptr<SessionQueryEngine> eng_;
};

}  // namespace

void registerSessionSearchPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "session-search"; m.package_name = "@deepseek-ai/dsh-experimental-session-search";
  m.icon = "search"; m.experimental = true; m.listed_by_default = false; m.hidden_until_enabled = true;
  m.name_zh = "会话搜索"; m.name_en = "Session search";
  m.desc_zh = "询问以往的工作，例如“上周我们是怎么修好连接池泄漏的？”，智能体会搜索同一工作区的历史会话来回答。";
  m.desc_en = "Ask about earlier work, such as “How did we fix the pool leak last week?”, and the agent searches your earlier sessions in the same workspace to answer.";
  m.detail_zh = "## 会话搜索 (`@deepseek-ai/dsh-experimental-session-search`)\n\n严格在同一工作区授权边界内检索历史对话、工具调用/结果与已被压缩遮蔽的事件帧，支持血缘追踪 (`session_trace`) 与完整事件读取 (`session_event_read`)。";
  m.detail_en = "## Session search (`@deepseek-ai/dsh-experimental-session-search`)\n\nWorkspace-scoped full-text search across prior sessions and shadowed events with `session_search`, `session_event_search`, `session_trace`, `session_event_trace`, and `session_event_read`.";
  m.config_schema = {{"max_results", "单次最大返回命中数", "Max Search Results", "单次搜索返回的最大授权命中条数", "Maximum authorized hits returned per search call", ConfigFieldKind::Int, 100, 1, 500, {}, {}},
                     {"search_timeout_ms", "搜索超时上限 (毫秒)", "Search Timeout (ms)", "全文检索的协作超时时间上限", "Cooperative full-text search deadline in milliseconds", ConfigFieldKind::Int, 30000, 1000, 300000, {}, {}}};
  m.declared_components = {{"tool", "session_search", "Full-text search strongest matching events across workspace sessions", true, true, "跨同一工作区历史会话全文检索最强匹配事件"},
                           {"tool", "session_event_search", "Search events by time, seq, or Surface state within one session", true, true, "在单个已授权会话内按时间/序号/Surface 检索事件"},
                           {"tool", "session_trace", "Trace session fork and subagent lineage", true, true, "追溯会话分叉与子代理完整上下游血缘"},
                           {"tool", "session_event_trace", "Inspect Surface replacements and sourceEventSeqs citations", true, true, "检查指定事件的 Surface 替换与源事件引用关系"},
                           {"tool", "session_event_read", "Read one unabridged event with neighboring summaries", true, true, "读取完整未截断事件及相邻上下文摘要"}};
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SessionSearchPlugin>(); });
}

}  // namespace dsh::plugin
