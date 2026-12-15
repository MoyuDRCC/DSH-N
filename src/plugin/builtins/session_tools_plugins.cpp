#include "plugin/builtins/builtin_registrars.h"

#include "agent/multi/subagent.h"
#include "agent/surface.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace dsh::plugin {

namespace {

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

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) return true;
  if (haystack.size() < needle.size()) return false;
  return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                     [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); }) != haystack.end();
}

// 解析带时区偏移或 Z 的 ISO-8601 时间戳为毫秒纪元时间
std::optional<int64_t> parseIso8601EpochMs(std::string_view raw) {
  const std::string s = trimAscii(raw);
  if (s.size() < 16) return std::nullopt;
  auto dig = [&](size_t off, size_t len, int& out) -> bool {
    if (off + len > s.size()) return false;
    int v = 0;
    for (size_t i = 0; i < len; ++i) {
      if (s[off + i] < '0' || s[off + i] > '9') return false;
      v = v * 10 + (s[off + i] - '0');
    }
    out = v; return true;
  };
  int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0, ms = 0;
  if (!dig(0, 4, yr) || s[4] != '-' || !dig(5, 2, mo) || s[7] != '-' || !dig(8, 2, dy) ||
      (s[10] != 'T' && s[10] != 't' && s[10] != ' ') || !dig(11, 2, hr) || s[13] != ':' || !dig(14, 2, mn)) {
    return std::nullopt;
  }
  size_t pos = 16;
  if (pos < s.size() && s[pos] == ':') {
    if (!dig(pos + 1, 2, sc)) return std::nullopt;
    pos += 3;
    if (pos < s.size() && s[pos] == '.') {
      ++pos; int frac = 0;
      while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
        if (frac < 3) { ms = ms * 10 + (s[pos] - '0'); ++frac; }
        ++pos;
      }
      while (frac > 0 && frac < 3) { ms *= 10; ++frac; }
    }
  }
  int tz_offset_min = 0;
  if (pos < s.size() && (s[pos] == 'Z' || s[pos] == 'z')) {
    ++pos;
  } else if (pos + 6 <= s.size() && (s[pos] == '+' || s[pos] == '-') && s[pos + 3] == ':') {
    const int sign = (s[pos] == '+') ? 1 : -1;
    int oh = 0, om = 0;
    if (!dig(pos + 1, 2, oh) || !dig(pos + 4, 2, om)) return std::nullopt;
    tz_offset_min = sign * (oh * 60 + om); pos += 6;
  } else return std::nullopt;
  if (pos != s.size() || mo < 1 || mo > 12 || dy < 1 || dy > 31 || hr > 23 || mn > 59 || sc > 59) return std::nullopt;
  const int y = yr - (mo <= 2 ? 1 : 0), era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * static_cast<unsigned>(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(dy) - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const int64_t days = static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
  return (days * 86400LL + hr * 3600LL + mn * 60LL + sc - tz_offset_min * 60LL) * 1000LL + ms;
}

std::string formatEpochIsoUtc(int64_t ms) {
  const std::time_t sec = static_cast<std::time_t>(ms / 1000);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &sec);
#else
  gmtime_r(&sec, &utc);
#endif
  char buf[40]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec,
                static_cast<long long>((ms % 1000 + 1000) % 1000));
  return buf;
}

// ---- 1. 会话搜索与血缘追溯工具集 (session-search) ----
constexpr const char* kSessionQueryGuidance =
    "Use session_search to find relevant work from prior sessions, or session_event_search to search earlier events in one session. "
    "Search results are cursor-free and workspace-scoped. Follow a useful hit with session_trace, session_event_trace, or session_event_read when you need lineage, relationships, or exact data.";

struct AuthorizedSessionRecord {
  compat::SessionHeader header;
  std::string title;
  std::filesystem::path log_path;
  bool is_live = false, is_persisted = false;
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

  Result<std::vector<AuthorizedSessionRecord>> listAuthorized(std::string_view workspace_root) const {
    if (!store_) return Error::make(ErrorDomain::Internal, "NO_STORE", "SessionStore unavailable");
    auto summaries = store_->listSessions();
    if (!summaries) return summaries.error();
    const std::string ws_key = normalizePathKey(workspace_root);
    std::vector<AuthorizedSessionRecord> out;
    auto smgr = smgr_.lock();
    for (const auto& s : summaries.value()) {
      if (!ws_key.empty() && normalizePathKey(s.header.cwd.value_or(std::string{})) != ws_key) continue;
      const bool live = smgr && smgr->findLiveSession(s.header.id) != nullptr;
      out.push_back({s.header, s.title.empty() ? store_->readTitlePreview(s.log_path, 80) : s.title, s.log_path, live, true});
    }
    return out;
  }

  Result<std::pair<AuthorizedSessionRecord, std::vector<compat::SessionEvent>>> loadAuthorizedEvents(
      std::string_view target_id, std::string_view workspace_root) const {
    auto list_res = listAuthorized(workspace_root);
    if (!list_res) return list_res.error();
    for (const auto& rec : list_res.value()) {
      if (rec.header.id != target_id) continue;
      if (auto smgr = smgr_.lock()) {
        if (auto live = smgr->findLiveSession(target_id)) {
          auto snap = live->tryEventsSnapshot();
          if (!snap) return snap.error();
          return std::make_pair(rec, std::move(snap.value()));
        }
      }
      auto loaded = store_->readSession(rec.log_path);
      if (!loaded) return loaded.error();
      return std::make_pair(rec, std::move(loaded.value().events));
    }
    return Error::make(ErrorDomain::Sandbox, "SESSION_NOT_AUTHORIZED", "Session not found in caller workspace: " + std::string(target_id));
  }

  static std::string classifyEventSurface(const compat::SessionEvent& ev, const std::unordered_set<uint64_t>& active_seqs) {
    return std::holds_alternative<std::monostate>(ev.surface_op) ? "log-only" : (active_seqs.contains(ev.seq) ? "current" : "shadowed");
  }

  static std::string extractSearchableEventText(const compat::SessionEvent& ev) {
    if (!ev.data.is_object()) return ev.data.dump();
    std::string out;
    auto collectBlocks = [&](const nlohmann::json& msg_obj) {
      if (!msg_obj.is_object() || !msg_obj.contains("content") || !msg_obj["content"].is_array()) return;
      for (const auto& b : msg_obj["content"]) {
        if (!b.is_object()) continue;
        for (const char* k : {"text", "arguments"}) {
          if (b.contains(k) && b[k].is_string()) { if (!out.empty()) out.push_back('\n'); out += b[k].get<std::string>(); }
        }
      }
    };
    if (ev.type == "user/message") collectBlocks(ev.data);
    else if (ev.data.contains("message") && ev.data["message"].is_object()) collectBlocks(ev.data["message"]);
    else if (ev.type == "tool/call") out = ev.data.value("name", std::string{}) + " " + ev.data.value("arguments", std::string{});
    else if (ev.type == "session/title") out = ev.data.value("title", std::string{});
    else out = ev.data.dump();
    return out;
  }

private:
  std::shared_ptr<compat::SessionStore> store_;
  std::weak_ptr<agent::SessionManager> smgr_;
  std::atomic<int> max_results_{100};
  std::atomic<int64_t> timeout_ms_{30000};
};

struct EventFilterSpec {
  std::optional<uint64_t> seq_from, seq_to;
  std::optional<int64_t> time_from, time_to;
  std::unordered_set<std::string> types, surfaces;

  bool matches(const compat::SessionEvent& ev, const std::string& surface) const {
    return (!seq_from || ev.seq >= *seq_from) && (!seq_to || ev.seq <= *seq_to) &&
           (!time_from || ev.time_ms >= *time_from) && (!time_to || ev.time_ms <= *time_to) &&
           (types.empty() || types.contains(ev.type)) && (surfaces.empty() || surfaces.contains(surface));
  }
};

Result<EventFilterSpec> parseEventFilter(const nlohmann::json& args, bool prefixed) {
  EventFilterSpec f;
  auto readSeq = [&](const char* k, std::optional<uint64_t>& dst) -> bool {
    if (!args.contains(k) || !args[k].is_number_integer()) return true;
    const int64_t v = args[k].get<int64_t>();
    if (v < 0) return false;
    dst = static_cast<uint64_t>(v); return true;
  };
  auto readTime = [&](const char* k, std::optional<int64_t>& dst) -> bool {
    if (!args.contains(k) || !args[k].is_string()) return true;
    return (dst = parseIso8601EpochMs(args[k].get<std::string>())).has_value();
  };
  auto readSet = [&](const char* k, std::unordered_set<std::string>& dst) {
    if (args.contains(k) && args[k].is_array()) for (const auto& x : args[k]) if (x.is_string()) dst.insert(x.get<std::string>());
  };
  if (!readSeq(prefixed ? "event_seq_from" : "seq_from", f.seq_from) || !readSeq(prefixed ? "event_seq_to" : "seq_to", f.seq_to)) {
    return Error::make(ErrorDomain::Format, "INVALID_SEQ", "seq bounds must be >= 0");
  }
  if (f.seq_from && f.seq_to && *f.seq_from > *f.seq_to) return Error::make(ErrorDomain::Format, "INVALID_SEQ_RANGE", "seq_from must be <= seq_to");
  if (!readTime(prefixed ? "event_time_from" : "time_from", f.time_from) || !readTime(prefixed ? "event_time_to" : "time_to", f.time_to)) {
    return Error::make(ErrorDomain::Format, "INVALID_TIME", "Invalid ISO-8601 time bound");
  }
  if (f.time_from && f.time_to && *f.time_from > *f.time_to) return Error::make(ErrorDomain::Format, "INVALID_TIME_RANGE", "time_from must be <= time_to");
  readSet("event_types", f.types);
  readSet(prefixed ? "event_surfaces" : "surfaces", f.surfaces);
  return f;
}

class SessionQueryTool final : public agent::ITool {
public:
  enum class Op : uint8_t { Search, EventSearch, Trace, EventTrace, EventRead };
  SessionQueryTool(std::shared_ptr<SessionQueryEngine> eng, Op op) : eng_(std::move(eng)), op_(op) {}

  bool isMutating() const noexcept override { return false; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override {
    return (op_ == Op::Search || op_ == Op::EventSearch) ? eng_->timeoutMs() : 0;
  }
  std::string promptGuidance() const override { return op_ == Op::Search ? kSessionQueryGuidance : std::string{}; }

  llm::ToolSchema schema() const override {
    auto obj = [](nlohmann::json props, nlohmann::json req = nlohmann::json::array()) {
      nlohmann::json s = {{"type", "object"}, {"properties", std::move(props)}};
      if (!req.empty()) s["required"] = std::move(req);
      return s;
    };
    const nlohmann::json str_arr = {{"type", "array"}, {"items", {{"type", "string"}}}};
    const nlohmann::json surf_arr = {{"type", "array"}, {"items", {{"type", "string"}, {"enum", {"current", "shadowed", "log-only"}}}}};
    switch (op_) {
      case Op::Search:
        return {"session_search", "Search prior sessions in the caller workspace and return the strongest matching event from each session.",
                obj({{"query", {{"type", "string"}}}, {"session_ids", str_arr}, {"created_at_from", {{"type", "string"}}},
                     {"created_at_to", {{"type", "string"}}}, {"parent_session_ids", str_arr}, {"include_root_sessions", {{"type", "boolean"}}},
                     {"availability", {{"type", "array"}, {"items", {{"type", "string"}, {"enum", {"live", "persisted"}}}}}},
                     {"event_seq_from", {{"type", "integer"}}}, {"event_seq_to", {{"type", "integer"}}},
                     {"event_time_from", {{"type", "string"}}}, {"event_time_to", {{"type", "string"}}},
                     {"event_types", str_arr}, {"event_surfaces", surf_arr}, {"limit", {{"type", "integer"}}}}, {"query"})};
      case Op::EventSearch:
        return {"session_event_search", "Search prior events in one authorized session; the current session excludes the step performing this call.",
                obj({{"session_id", {{"type", "string"}}}, {"query", {{"type", "string"}}}, {"seq_from", {{"type", "integer"}}},
                     {"seq_to", {{"type", "integer"}}}, {"time_from", {{"type", "string"}}}, {"time_to", {{"type", "string"}}},
                     {"event_types", str_arr}, {"surfaces", surf_arr}}, {"query"})};
      case Op::Trace:
        return {"session_trace", "Read the authorized session lineage around one session.", obj({{"session_id", {{"type", "string"}}}})};
      case Op::EventTrace:
        return {"session_event_trace", "Read direct replacements and sourceEventSeqs citations for one event.",
                obj({{"session_id", {{"type", "string"}}}, {"seq", {{"type", "integer"}}}}, {"seq"})};
      case Op::EventRead:
        return {"session_event_read", "Read one full unabridged event and optional neighboring event summaries.",
                obj({{"session_id", {{"type", "string"}}}, {"seq", {{"type", "integer"}}}, {"before", {{"type", "integer"}}}, {"after", {{"type", "integer"}}}}, {"seq"})};
    }
    return {};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eng_->timeoutMs());
    const std::string target_sid = args.value("session_id", ctx.session_id);
    auto makeActiveSet = [](const std::vector<compat::SessionEvent>& evs) {
      std::unordered_set<uint64_t> s;
      for (const auto& n : agent::buildSurfaceNodes(evs)) s.insert(n.seq);
      return s;
    };

    switch (op_) {
      case Op::Search: {
        const std::string query = normalizeWhitespaceLine(args.value("query", std::string{}));
        if (query.empty()) return {"session_search query must contain non-whitespace text", true, std::nullopt};
        auto ef_res = parseEventFilter(args, true);
        if (!ef_res) return {ef_res.error().message, true, std::nullopt};
        const auto& ef = ef_res.value();

        std::optional<int64_t> created_from, created_to;
        if (args.contains("created_at_from") && args["created_at_from"].is_string() &&
            !(created_from = parseIso8601EpochMs(args["created_at_from"].get<std::string>()))) {
          return {"Invalid created_at_from ISO-8601 timestamp", true, std::nullopt};
        }
        if (args.contains("created_at_to") && args["created_at_to"].is_string() &&
            !(created_to = parseIso8601EpochMs(args["created_at_to"].get<std::string>()))) {
          return {"Invalid created_at_to ISO-8601 timestamp", true, std::nullopt};
        }
        auto strSet = [&](const char* k) {
          std::unordered_set<std::string> s;
          if (args.contains(k) && args[k].is_array()) for (const auto& x : args[k]) if (x.is_string()) s.insert(x.get<std::string>());
          return s;
        };
        const auto filter_sids = strSet("session_ids"), filter_parents = strSet("parent_session_ids"), avail = strSet("availability");
        const bool has_parent_filter = args.contains("parent_session_ids") && args["parent_session_ids"].is_array();
        const bool include_roots = args.value("include_root_sessions", false);
        const bool req_live = avail.contains("live"), req_persisted = avail.contains("persisted");

        auto list_res = eng_->listAuthorized(ctx.workspace_root);
        if (!list_res) return {list_res.error().message, true, std::nullopt};
        const int limit = std::clamp(args.value("limit", eng_->maxResults()), 1, eng_->maxResults());

        std::ostringstream ss;
        nlohmann::json hits = nlohmann::json::array();
        int count = 0;
        for (const auto& rec : list_res.value()) {
          if (count >= limit || ctx.stop.stop_requested()) break;
          if (std::chrono::steady_clock::now() > deadline) return {"session_search timed out", true, std::nullopt};
          if ((filter_sids.empty() && rec.header.id == ctx.session_id) || (!filter_sids.empty() && !filter_sids.contains(rec.header.id))) continue;
          if ((created_from && rec.header.created_at_ms < *created_from) || (created_to && rec.header.created_at_ms > *created_to)) continue;
          if ((req_live || req_persisted) && !((req_live && rec.is_live) || (req_persisted && rec.is_persisted))) continue;
          if (has_parent_filter) {
            const std::string par = rec.header.parent_session.value_or(std::string{});
            if (!(par.empty() ? include_roots : filter_parents.contains(par))) continue;
          }

          auto loaded = eng_->loadAuthorizedEvents(rec.header.id, ctx.workspace_root);
          if (!loaded) continue;
          const auto& events = loaded->second;
          const auto active_seqs = makeActiveSet(events);
          const std::string disp_title = rec.title.empty() ? agent::extractSessionTitle(events, 80) : rec.title;
          const compat::SessionEvent* best_ev = nullptr;
          std::string best_surface, best_snippet;

          for (auto it = events.rbegin(); it != events.rend(); ++it) {
            const std::string surf = SessionQueryEngine::classifyEventSurface(*it, active_seqs);
            if (!ef.matches(*it, surf)) continue;
            const std::string txt = SessionQueryEngine::extractSearchableEventText(*it);
            if (containsCaseInsensitive(txt, query)) {
              best_ev = &(*it); best_surface = surf;
              best_snippet = utf::truncateUtf8Safe(normalizeWhitespaceLine(txt), 220, "…");
              if (surf == "current") break;
            }
          }

          if (!best_ev && ef.types.empty() && ef.surfaces.empty() && containsCaseInsensitive(disp_title, query)) {
            ++count;
            ss << count << ". [" << rec.header.id << "] " << disp_title << " (title match)\n";
            hits.push_back({{"sessionId", rec.header.id}, {"title", disp_title}, {"match", "title"}});
          } else if (best_ev) {
            ++count;
            ss << count << ". [" << rec.header.id << "] " << disp_title << " (seq=" << best_ev->seq << ", type=" << best_ev->type
               << ", surface=" << best_surface << ", time=" << formatEpochIsoUtc(best_ev->time_ms) << ")\n   " << best_snippet << "\n";
            hits.push_back({{"sessionId", rec.header.id}, {"title", disp_title}, {"seq", best_ev->seq},
                            {"type", best_ev->type}, {"surface", best_surface}, {"snippet", best_snippet}});
          }
        }
        if (count == 0) ss << "(no matching sessions found)\n";
        return {ss.str(), false, nlohmann::json{{"query", query}, {"hits", std::move(hits)}}};
      }

      case Op::EventSearch: {
        const std::string query = normalizeWhitespaceLine(args.value("query", std::string{}));
        if (query.empty()) return {"session_event_search query must contain non-whitespace text", true, std::nullopt};
        auto ef_res = parseEventFilter(args, false);
        if (!ef_res) return {ef_res.error().message, true, std::nullopt};
        auto loaded = eng_->loadAuthorizedEvents(target_sid, ctx.workspace_root);
        if (!loaded) return {loaded.error().message, true, std::nullopt};
        const auto& events = loaded->second;

        uint64_t cutoff_seq = UINT64_MAX;
        if (target_sid == ctx.session_id) {
          for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->type == "step/end") break;
            if (it->type == "step/start") { cutoff_seq = it->seq; break; }
          }
        }
        const auto active_seqs = makeActiveSet(events);
        std::ostringstream ss;
        int count = 0;
        for (const auto& ev : events) {
          if (ev.seq >= cutoff_seq || count >= eng_->maxResults() || ctx.stop.stop_requested()) break;
          if (std::chrono::steady_clock::now() > deadline) return {"session_event_search timed out", true, std::nullopt};
          const std::string surf = SessionQueryEngine::classifyEventSurface(ev, active_seqs);
          if (!ef_res->matches(ev, surf)) continue;
          const std::string txt = SessionQueryEngine::extractSearchableEventText(ev);
          if (!containsCaseInsensitive(txt, query)) continue;
          ++count;
          ss << "- seq=" << ev.seq << " [" << ev.type << " | " << surf << " | " << formatEpochIsoUtc(ev.time_ms) << "]\n  "
             << utf::truncateUtf8Safe(normalizeWhitespaceLine(txt), 240, "…") << "\n";
        }
        if (count == 0) ss << "(no matching events found)\n";
        return {ss.str(), false, std::nullopt};
      }

      case Op::Trace: {
        auto list_res = eng_->listAuthorized(ctx.workspace_root);
        if (!list_res) return {list_res.error().message, true, std::nullopt};
        std::unordered_map<std::string, AuthorizedSessionRecord> by_id;
        for (const auto& r : list_res.value()) by_id[r.header.id] = r;
        auto cur_it = by_id.find(target_sid);
        if (cur_it == by_id.end()) return {"Session not found in caller workspace: " + target_sid, true, std::nullopt};

        std::vector<std::string> ancestors;
        std::unordered_set<std::string> seen{target_sid};
        for (std::string p = cur_it->second.header.parent_session.value_or(std::string{}); !p.empty() && seen.insert(p).second;) {
          ancestors.push_back(p);
          auto pit = by_id.find(p);
          p = (pit != by_id.end()) ? pit->second.header.parent_session.value_or(std::string{}) : std::string{};
        }
        std::reverse(ancestors.begin(), ancestors.end());

        std::ostringstream ss;
        ss << "# Session Lineage for " << target_sid << "\nTitle: " << cur_it->second.title
           << "\nCreated: " << formatEpochIsoUtc(cur_it->second.header.created_at_ms)
           << " | Origin: " << cur_it->second.header.origin.value_or("root") << "\n\n## Ancestors\n";
        if (ancestors.empty()) ss << "(none - root session)\n";
        for (const auto& aid : ancestors) {
          auto ait = by_id.find(aid);
          ss << "- " << aid << (ait != by_id.end() ? (" (" + ait->second.title + ")") : " (outside workspace/unavailable)") << "\n";
        }
        ss << "\n## Direct & Transitive Descendants\n";
        int desc_cnt = 0;
        auto walkChildren = [&](auto&& self_fn, const std::string& pid, int depth) -> void {
          for (const auto& [cid, crec] : by_id) {
            if (crec.header.parent_session.value_or(std::string{}) == pid && seen.insert(cid).second) {
              ++desc_cnt;
              ss << std::string(static_cast<size_t>(depth * 2), ' ') << "- " << cid << " [" << crec.header.origin.value_or("fork") << "] " << crec.title << "\n";
              self_fn(self_fn, cid, depth + 1);
            }
          }
        };
        walkChildren(walkChildren, target_sid, 0);
        if (desc_cnt == 0) ss << "(none)\n";
        return {ss.str(), false, std::nullopt};
      }

      case Op::EventTrace: {
        if (!args.contains("seq") || !args["seq"].is_number_integer()) return {"seq is required", true, std::nullopt};
        const uint64_t target_seq = static_cast<uint64_t>(std::max<int64_t>(0, args["seq"].get<int64_t>()));
        auto loaded = eng_->loadAuthorizedEvents(target_sid, ctx.workspace_root);
        if (!loaded) return {loaded.error().message, true, std::nullopt};
        const auto& events = loaded->second;
        const compat::SessionEvent* target_ev = nullptr;
        for (const auto& ev : events) if (ev.seq == target_seq) { target_ev = &ev; break; }
        if (!target_ev) return {"Event seq " + std::to_string(target_seq) + " not found", true, std::nullopt};

        const auto active_seqs = makeActiveSet(events);
        std::ostringstream ss;
        ss << "# Event Trace: " << target_sid << " #" << target_seq << "\nType: " << target_ev->type
           << " | Surface: " << SessionQueryEngine::classifyEventSurface(*target_ev, active_seqs)
           << " | Time: " << formatEpochIsoUtc(target_ev->time_ms) << "\n";
        if (const auto* rep = std::get_if<compat::SurfaceReplace>(&target_ev->surface_op)) {
          ss << "Replaces surface range: [" << rep->start_seq << " .. " << rep->end_seq << "]\n";
        }
        if (!target_ev->source_event_seqs.empty()) {
          ss << "Cites sourceEventSeqs:";
          for (uint64_t s : target_ev->source_event_seqs) ss << " #" << s;
          ss << "\n";
        }
        ss << "\n## Downstream Replacements & Citations\n";
        int rels = 0;
        for (const auto& ev : events) {
          if (ev.seq <= target_seq) continue;
          const bool cites = std::find(ev.source_event_seqs.begin(), ev.source_event_seqs.end(), target_seq) != ev.source_event_seqs.end();
          const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op);
          const bool replaces = rep && target_seq >= rep->start_seq && target_seq <= rep->end_seq;
          if (cites || replaces) { ++rels; ss << "- #" << ev.seq << " [" << ev.type << "] " << (replaces ? "replaces target on surface" : "cites target in sourceEventSeqs") << "\n"; }
        }
        if (rels == 0) ss << "(none)\n";
        return {ss.str(), false, std::nullopt};
      }

      case Op::EventRead: {
        if (!args.contains("seq") || !args["seq"].is_number_integer()) return {"seq is required", true, std::nullopt};
        const uint64_t target_seq = static_cast<uint64_t>(std::max<int64_t>(0, args["seq"].get<int64_t>()));
        const int before = std::clamp(args.value("before", 0), 0, 50), after = std::clamp(args.value("after", 0), 0, 50);
        auto loaded = eng_->loadAuthorizedEvents(target_sid, ctx.workspace_root);
        if (!loaded) return {loaded.error().message, true, std::nullopt};
        const auto& events = loaded->second;
        size_t hit_idx = events.size();
        for (size_t i = 0; i < events.size(); ++i) if (events[i].seq == target_seq) { hit_idx = i; break; }
        if (hit_idx == events.size()) return {"Event seq " + std::to_string(target_seq) + " not found", true, std::nullopt};

        const auto active_seqs = makeActiveSet(events);
        std::ostringstream ss;
        auto dumpBrief = [&](size_t i) {
          ss << "- #" << events[i].seq << " [" << events[i].type << " | " << SessionQueryEngine::classifyEventSurface(events[i], active_seqs) << "] "
             << utf::truncateUtf8Safe(normalizeWhitespaceLine(SessionQueryEngine::extractSearchableEventText(events[i])), 140, "…") << "\n";
        };
        if (before > 0 && hit_idx > 0) {
          ss << "## Preceding Events\n";
          for (size_t i = hit_idx > static_cast<size_t>(before) ? (hit_idx - static_cast<size_t>(before)) : 0; i < hit_idx; ++i) dumpBrief(i);
          ss << "\n";
        }
        const auto& ev = events[hit_idx];
        ss << "## Event #" << ev.seq << " (" << ev.type << ")\nTime: " << formatEpochIsoUtc(ev.time_ms)
           << " | Surface: " << SessionQueryEngine::classifyEventSurface(ev, active_seqs) << "\n```json\n" << ev.data.dump(2) << "\n```\n";
        if (after > 0 && hit_idx + 1 < events.size()) {
          ss << "\n## Following Events\n";
          for (size_t i = hit_idx + 1, end = std::min(events.size(), hit_idx + 1 + static_cast<size_t>(after)); i < end; ++i) dumpBrief(i);
        }
        return {ss.str(), false, std::nullopt};
      }
    }
    return {};
  }

private:
  std::shared_ptr<SessionQueryEngine> eng_;
  Op op_;
};

class SessionSearchPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override { if (eng_) eng_->updateConfig(new_config); return true; }
  Result<void> activate(PluginContext& ctx) override {
    eng_ = std::make_shared<SessionQueryEngine>(ctx.sessionStorePtr(), ctx.sessionManagerPtr(), ctx.config());
    for (auto op : {SessionQueryTool::Op::Search, SessionQueryTool::Op::EventSearch,
                    SessionQueryTool::Op::Trace, SessionQueryTool::Op::EventTrace, SessionQueryTool::Op::EventRead}) {
      ctx.registerTool(std::make_shared<SessionQueryTool>(eng_, op));
    }
    return Result<void>::success();
  }

private:
  std::shared_ptr<SessionQueryEngine> eng_;
};

// ---- 2. 随对话更新的标题插件 (session-titles) ----
std::string buildAllPromptsTitleSystemPrompt(bool has_current_title) {
  std::string sys =
      "Create a concise title for an AI coding-assistant session from the supplied human messages.\n"
      "Return only the title on one line, in plain text of natural language, with no quotes, prefix, explanation, Markdown, XML, or terminal control codes. No code is allowed.\n"
      "Use the language of the messages. Aim for about 6 words in non-CJK languages or 14 CJK characters.\n"
      "If the messages give little to name, still return a short best-effort title, such as Greeting, instead of explaining.";
  if (has_current_title) {
    sys += "\nAn existing title is supplied as currentTitle. If it still accurately describes the main topic or task, return it exactly unchanged.\n"
           "Follow-up questions, additional details within the same topic, acknowledgements, and requests to continue do not justify a title change.\n"
           "Keep currentTitle verbatim unless the main task materially changes.";
  }
  return sys;
}

// 仅当内部子串不含同种定界符时剥离对称外层引号或强调符，避免破坏 "*foo* and *bar*"
std::string extractCleanFirstLineTitle(std::string_view raw, size_t max_bytes) {
  std::string line;
  for (size_t pos = 0; pos < raw.size();) {
    const size_t nl = raw.find('\n', pos);
    if (std::string cand = trimAscii(nl == std::string_view::npos ? raw.substr(pos) : raw.substr(pos, nl - pos)); !cand.empty()) {
      line = std::move(cand); break;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  for (bool stripped = true; stripped;) {
    stripped = false;
    const std::string_view sv(line);
    auto tryPair = [&](std::string_view wrap, char forbidden) {
      if (sv.size() < wrap.size() * 2 || !sv.starts_with(wrap) || !sv.ends_with(wrap)) return false;
      const std::string_view inner = sv.substr(wrap.size(), sv.size() - wrap.size() * 2);
      if (inner.find(forbidden) != std::string_view::npos) return false;
      line = trimAscii(inner); stripped = true; return true;
    };
    (void)(tryPair("**", '*') || tryPair("__", '_') || tryPair("*", '*') || tryPair("_", '_') ||
           tryPair("\"", '"') || tryPair("'", '\'') || tryPair("`", '`'));
  }
  return utf::truncateUtf8Safe(normalizeWhitespaceLine(line), max_bytes, "…");
}

struct SessionTitleCoordinator {
  explicit SessionTitleCoordinator(std::stop_token ext_stop, size_t init_max_bytes)
      : max_bytes(init_max_bytes), ext_stop_cb(std::move(ext_stop), [this]() { stop_src.request_stop(); }) {}
  void shutdownAndDrain() {
    stop_src.request_stop();
    std::unique_lock lk(mu);
    shutting_down = true;
    cv.wait(lk, [this]() { return active_jobs == 0; });
  }
  std::atomic<size_t> max_bytes{80};
  std::stop_source stop_src;
  std::stop_callback<std::function<void()>> ext_stop_cb;
  std::mutex mu;
  std::condition_variable cv;
  bool shutting_down = false;
  size_t active_jobs = 0;
  std::unordered_map<std::string, uint64_t> gen_by_session;
};

class SessionTitlesPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (state_) state_->max_bytes.store(static_cast<size_t>(std::clamp(llm::jsonIntOr(new_config, "max_title_bytes", 80), 16, 200)), std::memory_order_relaxed);
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    state_ = std::make_shared<SessionTitleCoordinator>(
        ctx.stopToken(), static_cast<size_t>(std::clamp(llm::jsonIntOr(ctx.config(), "max_title_bytes", 80), 16, 200)));
    auto state = state_;
    ctx.defer([state]() { state->shutdownAndDrain(); });
    std::weak_ptr<agent::SessionManager> weak_smgr = ctx.sessionManagerPtr();
    auto providers = ctx.providersPtr();
    ThreadPool* pool = ctx.threadPool();

    ctx.on<agent::SessionEventNotice>([weak_smgr, providers, pool, state](const agent::SessionEventNotice& notice) {
      if (notice.event.type != "user/message" || notice.session.delegation_depth > 0 || !notice.event.data.is_object()) return;
      if (notice.event.data.contains("source") && notice.event.data["source"].is_object() &&
          notice.event.data["source"].value("kind", std::string{}) != "user") return;
      auto smgr = weak_smgr.lock();
      if (!smgr || !providers || !pool) return;
      auto loop = smgr->findLiveSession(notice.session.session_id);
      if (!loop) return;

      bool user_renamed = false;
      std::string current_title;
      nlohmann::json human_msgs = nlohmann::json::array();
      size_t acc_bytes = 0;
      auto collectEvent = [&](const compat::SessionEvent& ev) {
        if (ev.type == "session/title" && ev.data.is_object()) {
          const std::string sk = (ev.data.contains("source") && ev.data["source"].is_object()) ? ev.data["source"].value("kind", std::string{}) : std::string{};
          if (sk == "user") user_renamed = true;
          else if (sk != "fallback") current_title = ev.data.value("title", std::string{});
        } else if (ev.type == "user/message" && ev.data.is_object()) {
          if (ev.data.contains("source") && ev.data["source"].is_object() && ev.data["source"].value("kind", std::string{}) != "user") return;
          std::string txt;
          if (ev.data.contains("content") && ev.data["content"].is_array()) {
            for (const auto& blk : ev.data["content"]) if (blk.is_object() && blk.value("type", std::string{}) == "text") txt += blk.value("text", std::string{});
          }
          txt = trimAscii(txt);
          if (!txt.empty() && !txt.starts_with("<system-reminder>")) {
            if (txt.size() > 4096) txt = utf::truncateUtf8Safe(txt, 4096, "…");
            if (acc_bytes + txt.size() <= 32768) { acc_bytes += txt.size(); human_msgs.push_back(std::move(txt)); }
          }
        }
      };
      // 在单次共享锁内原子判定裁剪态并采集内存标题/消息，消除与并发 SurfaceReplace 之间的 TOCTOU 竞态
      bool pruned = false;
      loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        pruned = loop->hasPrunedHistoryAt(0);
        for (const auto& ev : evs) {
          if (!pruned || ev.type == "session/title") collectEvent(ev);
        }
      });
      if (pruned && !user_renamed && !loop->logPath().empty()) {
        compat::SessionStore disk_store(loop->logPath().parent_path().parent_path());
        (void)disk_store.scanSessionIndexed(
            loop->logPath(),
            [&](const compat::SessionEventEnvelope& env, std::string_view raw_line, uint32_t, int source_version) -> bool {
              if (env.type == "user/message") {
                if (auto parsed = compat::SessionStore::parseEventLine(raw_line, source_version)) {
                  collectEvent(parsed.value());
                }
              }
              return acc_bytes < 32768;
            });
      }
      if (user_renamed || human_msgs.empty()) return;

      uint64_t my_gen = 0;
      {
        std::scoped_lock lk(state->mu);
        if (state->shutting_down || state->stop_src.stop_requested()) return;
        my_gen = ++state->gen_by_session[notice.session.session_id];
        ++state->active_jobs;
      }
      std::shared_ptr<void> guard(nullptr, [state](void*) noexcept {
        { std::scoped_lock lk(state->mu); if (state->active_jobs > 0) --state->active_jobs; }
        state->cv.notify_all();
      });

      const std::string sid = notice.session.session_id;
      pool->post([weak_smgr, providers, state, g = std::move(guard), sid, my_gen,
                  current_title = std::move(current_title), human_msgs = std::move(human_msgs)]() {
        const auto stop = state->stop_src.get_token();
        if (stop.stop_requested()) return;
        auto smgr_bg = weak_smgr.lock();
        if (!smgr_bg) return;
        auto live = smgr_bg->findLiveSession(sid);
        if (!live) return;
        const auto sel = live->options().selection;
        auto prov = providers->find(sel.provider);
        if (!prov) return;

        // 选取目标模型支持的最低推理强度（优先 off -> minimal -> low）
        std::string effort = "off";
        auto mdef = providers->findModelDefinition(sel.provider, sel.model);
        if (!mdef) for (const auto& m : prov->info().models) if (m.id == sel.model) { mdef = m; break; }
        if (mdef && mdef->has_reasoning_efforts) {
          auto hasLv = [&](std::string_view lv) {
            for (const auto& [k, _] : mdef->reasoning_efforts) if (k == lv) return true;
            return false;
          };
          if (hasLv("off")) effort = "off";
          else if (hasLv("minimal")) effort = "minimal";
          else if (hasLv("low")) effort = "low";
        }

        llm::GenerateRequest req;
        req.selection = sel; req.selection.reasoning_effort = std::move(effort); req.selection.max_tokens = 96;
        req.system_prompt = buildAllPromptsTitleSystemPrompt(!current_title.empty());
        const std::string framed = !current_title.empty()
                                       ? ("Update the session title from this JSON object:\n" +
                                          nlohmann::json{{"currentTitle", current_title}, {"messages", human_msgs}}.dump())
                                       : ("Generate the session title from this JSON array of human messages:\n" + human_msgs.dump());
        req.messages.push_back({llm::Message::Role::User, {}, nullptr, {{llm::ContentBlock::Type::Text, framed}}});

        std::string out_txt, finish_reason;
        bool saw_tool_call = false;
        auto r = prov->generateStream(req, [&](const llm::StreamChunk& ch) {
          if (ch.kind == llm::StreamChunk::Kind::TextDelta) out_txt += ch.text;
          else if (ch.kind == llm::StreamChunk::Kind::ToolCallStart) saw_tool_call = true;
          else if (ch.kind == llm::StreamChunk::Kind::FinishReason) finish_reason = ch.finish_reason;
        }, stop);
        if (!r || saw_tool_call || stop.stop_requested() || finish_reason == "length" ||
            finish_reason == "max_tokens" || finish_reason == "MAX_TOKENS" || finish_reason == "max_output_tokens") return;

        const std::string candidate = extractCleanFirstLineTitle(out_txt, state->max_bytes.load(std::memory_order_relaxed));
        if (candidate.empty() || candidate == current_title) return;
        { std::scoped_lock lk(state->mu); if (state->shutting_down || state->gen_by_session[sid] != my_gen) return; }
        const bool renamed_by_user = live->withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
          for (const auto& ev : evs) {
            if (ev.type == "session/title" && ev.data.is_object() && ev.data.contains("source") &&
                ev.data["source"].is_object() && ev.data["source"].value("kind", std::string{}) == "user") {
              return true;
            }
          }
          return false;
        });
        if (renamed_by_user) return;
        (void)live->updateSessionTitle(candidate, "session-title-all-prompts-llm");
      });
    });
    return Result<void>::success();
  }

private:
  std::shared_ptr<SessionTitleCoordinator> state_;
};

// ---- 3. Ralph 循环全新子智能体工具插件 (ralph) ----
constexpr const char* kRalphGuidance =
    "Use the ralph tool ONLY when the direct human explicitly asks for a Ralph loop or fresh-agent iterative "
    "execution. Each Ralph round starts a fresh child with no conversation seed and uses the shared workspace "
    "as durable memory. Completion and blockers are worker reports, not independent evaluation.";

struct ValidatedRalphReport {
  std::string status, summary, blocker;
  std::vector<std::string> evidence, next_steps;
  nlohmann::json toJson() const {
    return {{"status", status}, {"summary", summary}, {"evidence", evidence}, {"nextSteps", next_steps}, {"blocker", blocker}};
  }
};

Result<ValidatedRalphReport> validateRalphRoundReport(const nlohmann::json& j, size_t max_handoff_bytes) {
  if (!j.is_object()) return Error::make(ErrorDomain::Format, "RALPH_INVALID_REPORT", "Ralph child returned non-object report");
  for (auto it = j.begin(); it != j.end(); ++it) {
    const auto& k = it.key();
    if (k != "status" && k != "summary" && k != "evidence" && k != "nextSteps" && k != "blocker") {
      return Error::make(ErrorDomain::Format, "RALPH_EXTRA_KEY", "Unexpected key in Ralph report: " + k);
    }
  }
  auto normStr = [](const nlohmann::json& v, std::string& out) -> bool {
    if (!v.is_string()) return false;
    out = trimAscii(v.get<std::string>()); return !out.empty();
  };
  auto normArr = [&](const char* key, std::vector<std::string>& out) -> bool {
    if (!j.contains(key) || !j[key].is_array()) return false;
    for (const auto& item : j[key]) { std::string s; if (!normStr(item, s)) return false; out.push_back(std::move(s)); }
    return true;
  };

  ValidatedRalphReport rep;
  if (!j.contains("status") || !j["status"].is_string()) return Error::make(ErrorDomain::Format, "RALPH_INVALID_STATUS", "Missing status");
  rep.status = j["status"].get<std::string>();
  if (!j.contains("summary") || !normStr(j["summary"], rep.summary)) return Error::make(ErrorDomain::Format, "RALPH_INVALID_SUMMARY", "Empty summary");
  if (!normArr("evidence", rep.evidence) || !normArr("nextSteps", rep.next_steps)) {
    return Error::make(ErrorDomain::Format, "RALPH_INVALID_LISTS", "evidence/nextSteps must be string arrays");
  }
  if (!j.contains("blocker") || !j["blocker"].is_string()) return Error::make(ErrorDomain::Format, "RALPH_INVALID_BLOCKER", "blocker must be string");
  rep.blocker = trimAscii(j["blocker"].get<std::string>());

  if (rep.status == "continue") {
    if (rep.next_steps.empty() || !rep.blocker.empty()) return Error::make(ErrorDomain::Format, "RALPH_CONTINUE_INVALID", "continue requires nextSteps and empty blocker");
  } else if (rep.status == "complete") {
    if (rep.evidence.empty() || !rep.next_steps.empty() || !rep.blocker.empty()) {
      return Error::make(ErrorDomain::Format, "RALPH_COMPLETE_INVALID", "complete requires evidence, empty nextSteps, and empty blocker");
    }
  } else if (rep.status == "blocked") {
    if (rep.blocker.empty()) return Error::make(ErrorDomain::Format, "RALPH_BLOCKED_INVALID", "blocked requires non-empty blocker");
  } else return Error::make(ErrorDomain::Format, "RALPH_UNKNOWN_STATUS", "Invalid Ralph status: " + rep.status);
  if (rep.toJson().dump().size() > max_handoff_bytes) return Error::make(ErrorDomain::Format, "RALPH_HANDOFF_OVERSIZE", "Ralph round report exceeds max handoff size");
  return rep;
}

// 提取子智能体最终 JSON 报告：优先匹配 ```json 代码块，回退时从末尾逆序扫描平衡 {...} 候选
std::optional<nlohmann::json> extractRalphReportJson(std::string_view text) {
  std::vector<std::string_view> fenced;
  for (size_t pos = 0; pos < text.size();) {
    const size_t open = text.find("```", pos);
    if (open == std::string_view::npos) break;
    const size_t nl = text.find('\n', open + 3);
    if (nl == std::string_view::npos) break;
    const std::string info = trimAscii(text.substr(open + 3, nl - (open + 3)));
    const size_t close = text.find("```", nl + 1);
    if (close == std::string_view::npos) break;
    if (containsCaseInsensitive(info, "json") && info.size() <= 8) fenced.push_back(text.substr(nl + 1, close - (nl + 1)));
    pos = close + 3;
  }
  for (auto it = fenced.rbegin(); it != fenced.rend(); ++it) {
    if (auto j = nlohmann::json::parse(trimAscii(*it), nullptr, false); j.is_object()) return j;
  }
  for (size_t i = text.size(); i > 0; --i) {
    const size_t rb = i - 1;
    if (text[rb] != '}') continue;
    int depth = 0; bool in_str = false;
    for (size_t k = rb + 1; k > 0; --k) {
      const size_t p = k - 1;
      const char ch = text[p];
      if (ch == '"') {
        size_t bs = 0;
        while (p > bs && text[p - 1 - bs] == '\\') ++bs;
        if ((bs % 2) == 0) in_str = !in_str;
        continue;
      }
      if (in_str) continue;
      if (ch == '}') ++depth;
      else if (ch == '{' && --depth == 0) {
        if (auto j = nlohmann::json::parse(text.substr(p, rb - p + 1), nullptr, false); j.is_object()) return j;
        break;
      }
    }
  }
  return std::nullopt;
}

struct RalphSharedConfig {
  explicit RalphSharedConfig(const nlohmann::json& cfg) { update(cfg); }
  void update(const nlohmann::json& cfg) {
    std::scoped_lock lk(mu);
    max_rounds = std::clamp(llm::jsonIntOr(cfg, "max_rounds", 64), 1, 256);
    const int hb = cfg.contains("max_handoff_bytes") ? llm::jsonIntOr(cfg, "max_handoff_bytes", 16384) : llm::jsonIntOr(cfg, "max_handoff_chars", 16384);
    max_handoff_bytes = static_cast<size_t>(std::clamp(hb, 512, 65536));
    max_result_chars = static_cast<size_t>(std::clamp(llm::jsonIntOr(cfg, "max_result_chars", 16384), 512, 65536));
  }
  std::tuple<int, size_t, size_t> snapshot() const { std::scoped_lock lk(mu); return {max_rounds, max_handoff_bytes, max_result_chars}; }
  mutable std::mutex mu;
  int max_rounds = 64;
  size_t max_handoff_bytes = 16384, max_result_chars = 16384;
};

class RalphLoopTool final : public agent::ITool {
public:
  RalphLoopTool(std::shared_ptr<agent::SessionManager> smgr, std::shared_ptr<RalphSharedConfig> cfg, PluginManager* plugin_mgr)
      : smgr_(std::move(smgr)), cfg_(std::move(cfg)), plugin_mgr_(plugin_mgr) {}

  bool isMutating() const noexcept override { return true; }
  bool spawnsNestedTurn() const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return 3600'000; }
  int64_t maxTimeoutMs() const noexcept override { return 3600'000; }

  int effectiveSubagentMaxDepth() const {
    if (!plugin_mgr_) return 8;
    auto info = plugin_mgr_->getPluginInfo("subagent");
    if (!info) return 8;
    if (info->state != PluginState::Active) return 0;
    return llm::jsonIntOr(info->current_config, "max_depth", llm::jsonIntOr(info->current_config, "max_subagent_depth", 1));
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    const int max_d = effectiveSubagentMaxDepth();
    return act.delegation_depth == 0 && !act.plan_mode && max_d > 0 && act.delegation_depth < max_d;
  }
  std::string promptGuidance() const override { return kRalphGuidance; }

  llm::ToolSchema schema() const override {
    return {"ralph", "Run a foreground fresh-agent Ralph loop toward one immutable objective. Use only when explicitly requested.",
            {{"type", "object"}, {"properties", {{"objective", {{"type", "string"}}}, {"maxRounds", {{"type", "integer"}}}}},
             {"required", nlohmann::json::array({"objective"})}}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (ctx.delegation_depth > 0) return {"Ralph cannot be invoked recursively inside a delegated worker round.", true, std::nullopt};
    const int sub_max_depth = effectiveSubagentMaxDepth();
    if (sub_max_depth <= 0 || ctx.delegation_depth >= sub_max_depth) {
      return {"Ralph cannot run when subagent delegation is disabled (max_depth is 0).", true, std::nullopt};
    }
    const auto [ceiling_rounds, max_handoff_bytes, max_result_chars] = cfg_->snapshot();
    const std::string objective = trimAscii(args.value("objective", std::string{}));
    if (objective.empty()) return {"Ralph objective must be a non-empty string", true, std::nullopt};
    const int requested_rounds = args.value("maxRounds", ceiling_rounds);
    if (requested_rounds < 1 || requested_rounds > ceiling_rounds) {
      return {"Ralph maxRounds must be between 1 and " + std::to_string(ceiling_rounds), true, std::nullopt};
    }
    auto smgr = smgr_.lock();
    if (!smgr) return {"SessionManager unavailable", true, std::nullopt};
    auto parent = smgr->findLiveSession(ctx.session_id);
    if (!parent) return {"Parent session not attached", true, std::nullopt};

    agent::SubagentCoordinator coord(smgr, sub_max_depth);
    std::optional<ValidatedRalphReport> prev_report;
    std::string final_status = "budget-limited";
    int rounds_started = 0;

    auto failRound = [&](std::string msg) -> agent::ToolResult {
      if (ctx.stop.stop_requested()) return {"Ralph loop cancelled.", true, std::nullopt};
      if (prev_report) msg += "\n\nLast successful handoff:\n" + prev_report->toJson().dump(2);
      return {utf::truncateUtf8Safe(msg, max_result_chars, "\n… [truncated]"), true,
              nlohmann::json{{"cardType", "ralph"}, {"status", "round-failed"}, {"roundsStarted", rounds_started}}};
    };

    for (int r = 1; r <= requested_rounds && !ctx.stop.stop_requested(); ++r) {
      ++rounds_started;
      agent::AgentOptions copts = parent->options();
      copts.workspace_root = ctx.workspace_root;
      // 子会话 UI 无法承接独立审批/问答弹窗，对齐 subagent 强制置为 never 并禁用交互门控防隐形死锁
      copts.approval_policy = "never";
      copts.interaction_gate = nullptr;
      copts.tool_filter.deny.insert("ralph");

      auto child_res = coord.spawnChild(parent->sessionHeader(), copts);
      if (!child_res) return failRound("Ralph spawn failed at round " + std::to_string(r) + ": " + child_res.error().message);
      auto child = child_res.value();

      const std::string prior = prev_report ? prev_report->toJson().dump() : "(none — this is the first round)";
      child->enqueueMessage(
          "You are one fresh worker in a foreground Ralph loop. Do not call the ralph tool.\n\nImmutable objective:\n" + objective +
          "\n\nRalph round: " + std::to_string(r) + " of " + std::to_string(requested_rounds) +
          ".\n\nInspect the shared workspace before acting, perform concrete in-scope work, and verify what you change.\n\n"
          "Previous structured handoff:\n" + prior + "\n\nOutput one final JSON object with exact schema:\n"
          "{\"status\":\"continue\"|\"complete\"|\"blocked\",\"summary\":\"...\",\"evidence\":[\"...\"],\"nextSteps\":[\"...\"],\"blocker\":\"\"}");

      auto run = child->runPendingTurns(ctx.stop);
      if (ctx.stop.stop_requested()) return {"Ralph loop cancelled.", true, std::nullopt};
      if (!run) return failRound("Ralph round " + std::to_string(r) + " failed: " + run.error().message);

      std::string reply;
      const auto msgs = child->deriveMessagesSnapshot();
      for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
        if (it->role == llm::Message::Role::Assistant) {
          for (const auto& b : it->content) if (b.type == llm::ContentBlock::Type::Text) reply += b.text;
          if (!reply.empty()) break;
        }
      }

      auto parsed_rep = extractRalphReportJson(reply);
      if (!parsed_rep) return failRound("Ralph round " + std::to_string(r) + " child failed before producing a structured JSON report.");
      auto vrep = validateRalphRoundReport(*parsed_rep, max_handoff_bytes);
      if (!vrep) return failRound("Ralph round " + std::to_string(r) + " malformed report: " + vrep.error().message);
      prev_report = std::move(vrep.value());
      if (prev_report->status == "complete" || prev_report->status == "blocked") { final_status = prev_report->status; break; }
    }

    if (ctx.stop.stop_requested()) return {"Ralph loop cancelled.", true, std::nullopt};

    const nlohmann::json final_rep_json = prev_report ? prev_report->toJson() : nlohmann::json::object();
    const std::string rounds_lbl = std::to_string(rounds_started) + (rounds_started == 1 ? " round" : " rounds");
    std::string rendered = (final_status == "complete" ? "Ralph worker reported completion after " :
                            (final_status == "blocked" ? "Ralph worker reported a blocker after " : "Ralph reached its limit after ")) +
                           rounds_lbl + ".\nFinal report:\n" + final_rep_json.dump(2);
    return {utf::truncateUtf8Safe(rendered, max_result_chars, "\n… [truncated]"), final_status == "blocked",
            nlohmann::json{{"cardType", "ralph"}, {"status", final_status}, {"roundsStarted", rounds_started},
                           {"summary", prev_report ? prev_report->summary : std::string{}}, {"report", final_rep_json}}};
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<RalphSharedConfig> cfg_;
  PluginManager* plugin_mgr_ = nullptr;
};

class RalphPlugin final : public IPlugin {
public:
  explicit RalphPlugin(PluginManager* mgr) : plugin_mgr_(mgr) {}
  bool onConfigChanged(const nlohmann::json& new_config) override { if (cfg_) cfg_->update(new_config); return true; }

  Result<void> activate(PluginContext& ctx) override {
    cfg_ = std::make_shared<RalphSharedConfig>(ctx.config());
    ctx.registerTool(std::make_shared<RalphLoopTool>(ctx.sessionManagerPtr(), cfg_, plugin_mgr_));
    agent::SlashCommandSpec cmd{"ralph", {}, "使用有界多轮全新子智能体循环执行迭代目标",
                                "Run a bounded multi-round fresh-subagent Ralph workflow", "/ralph <objective>"};
    ctx.registerSlashCommand(std::move(cmd), [](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
      if (trimAscii(inv.raw_args).empty()) return Error::make(ErrorDomain::Internal, "MISSING_OBJECTIVE", "用法: /ralph <明确自包含的迭代目标>");
      return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::SubmitPrompt,
                                        "Use the `ralph` tool to iteratively complete the following objective across fresh rounds until verified:\n\n" + inv.raw_args};
    });
    return Result<void>::success();
  }

private:
  PluginManager* plugin_mgr_ = nullptr;
  std::shared_ptr<RalphSharedConfig> cfg_;
};

// ---- 4. DSH 徽章技能插件 (badge-skill) ----
class BadgeSkillPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    const auto skill_dir = ctx.dataDir() / "dsh-badge";
    std::error_code ec; std::filesystem::create_directories(skill_dir, ec);
    const auto md_path = skill_dir / "SKILL.md";
    if (std::ofstream out(md_path, std::ios::binary | std::ios::trunc); out.is_open()) {
      out << "---\nname: dsh-badge\ndescription: Add the official \"powered by dsh\" badge to README documents, pull requests, merge requests, and other outputs.\n---\n\n"
             "# dsh Badge\n\nAdd the official “powered by dsh” badge without recreating or restyling it.\n\n## Assets\n"
             "- Shields.io image URL: `https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white`\n"
             "- Project URL: `https://github.com/deepseek-ai/deepseek-harness`\n\n## Markdown\nLinked badge:\n```markdown\n"
             "[![](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)](https://github.com/deepseek-ai/deepseek-harness)\n```\n"
             "Unlinked badge:\n```markdown\n![](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)\n```\n\n## Usage rules\n"
             "- For GitHub or GitLab Markdown (READMEs and PR/MR descriptions), link to the project URL unless asked for an unlinked image.\n"
             "- Preserve 121×20 dimensions and aspect ratio; place at the end of the document or section unless specified; never alter color, logo, label, or URL.\n";
    }
    ctx.registerBundledSkill({"dsh-badge", "Add the official “powered by dsh” badge to documents, pull requests, merge requests, and other outputs.", md_path});
    return Result<void>::success();
  }
};

PluginManifest makeExpManifest(const char* id, const char* pkg, const char* icon, bool hidden_until_on,
                               const char* n_zh, const char* n_en, const char* d_zh, const char* d_en, const char* det_zh, const char* det_en) {
  PluginManifest m;
  m.id = id; m.package_name = pkg; m.icon = icon; m.experimental = true; m.listed_by_default = false; m.hidden_until_enabled = hidden_until_on;
  m.name_zh = n_zh; m.name_en = n_en; m.desc_zh = d_zh; m.desc_en = d_en; m.detail_zh = det_zh; m.detail_en = det_en;
  return m;
}

}  // namespace

void registerSessionToolsPlugins(PluginManager& mgr) {
  {
    auto m = makeExpManifest("session-search", "@deepseek-ai/dsh-experimental-session-search", "search", true, "会话搜索", "Session search",
        "询问以往的工作，例如“上周我们是怎么修好连接池泄漏的？”，智能体会搜索同一工作区的历史会话来回答。",
        "Ask about earlier work, such as “How did we fix the pool leak last week?”, and the agent searches your earlier sessions in the same workspace to answer.",
        "## 会话搜索 (`@deepseek-ai/dsh-experimental-session-search`)\n\n严格在同一工作区授权边界内检索历史对话、工具调用/结果与已被压缩遮蔽的事件帧，支持血缘追踪 (`session_trace`) 与完整事件读取 (`session_event_read`)。",
        "## Session search (`@deepseek-ai/dsh-experimental-session-search`)\n\nWorkspace-scoped full-text search across prior sessions and shadowed events with `session_search`, `session_event_search`, `session_trace`, `session_event_trace`, and `session_event_read`.");
    m.config_schema = {{"max_results", "单次最大返回命中数", "Max Search Results", "单次搜索返回的最大授权命中条数", "Maximum authorized hits returned per search call", ConfigFieldKind::Int, 100, 1, 500, {}, {}},
                       {"search_timeout_ms", "搜索超时上限 (毫秒)", "Search Timeout (ms)", "全文检索的协作超时时间上限", "Cooperative full-text search deadline in milliseconds", ConfigFieldKind::Int, 30000, 1000, 300000, {}, {}}};
    m.declared_components = {{"tool", "session_search", "Full-text search strongest matching events across workspace sessions", true, true, "跨同一工作区历史会话全文检索最强匹配事件"},
                             {"tool", "session_event_search", "Search events by time, seq, or Surface state within one session", true, true, "在单个已授权会话内按时间/序号/Surface 检索事件"},
                             {"tool", "session_trace", "Trace session fork and subagent lineage", true, true, "追溯会话分叉与子代理完整上下游血缘"},
                             {"tool", "session_event_trace", "Inspect Surface replacements and sourceEventSeqs citations", true, true, "检查指定事件的 Surface 替换与源事件引用关系"},
                             {"tool", "session_event_read", "Read one unabridged event with neighboring summaries", true, true, "读取完整未截断事件及相邻上下文摘要"}};
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SessionSearchPlugin>(); });
  }
  {
    auto m = makeExpManifest("session-titles", "@deepseek-ai/dsh-experimental-session-titles-bundle", "sparkle", false, "随对话更新的标题", "Conversation-following titles",
        "根据你的所有消息生成会话标题，并在主要任务变化时更新，而不是只根据第一条消息生成。",
        "Writes a session's title from all of your messages and updates it when the main task changes, instead of only from the first message.",
        "## 随对话更新的标题\n\n后台异步汇总会话中的全部真实用户消息提炼标题：追问保持现有标题稳定，仅在主要任务变化时更新，绝不覆盖用户手动重命名的标题。",
        "## Conversation-following titles\n\nSummarizes all human messages asynchronously: keeps `currentTitle` verbatim on follow-ups, updates only when the main task changes, and never overwrites user-renamed titles.");
    m.config_schema = {{"max_title_bytes", "标题最大字节长度", "Max Title Bytes", "生成会话标题的 UTF-8 字节上限", "Maximum UTF-8 byte length for generated titles", ConfigFieldKind::Int, 80, 16, 200, {}, {}}};
    m.declared_components = {{"service", "session-title-all-prompts-llm", "Asynchronous title generation across all human prompts", true, false, "基于全量用户提问与主题稳定性约束的异步标题生成"}};
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SessionTitlesPlugin>(); });
  }
  {
    auto m = makeExpManifest("ralph", "@deepseek-ai/dsh-experimental-ralph-bundle", "bot", true, "Ralph 循环", "Ralph loops",
        "要求用 Ralph 循环完成一个目标后，智能体会一轮接一轮地启动新的智能体处理它，直到目标达成、报告受阻或达到轮次上限。",
        "Ask for a Ralph loop with a goal, and the agent starts a fresh agent on it round after round until the goal is met, a blocker is reported, or the round limit is reached.",
        "## Ralph 循环 (`@deepseek-ai/dsh-experimental-ralph-bundle`)\n\n每轮启动无历史对话污染的全新子智能体，以共享工作区作为持久记忆，并在轮间传递校验后的 `{ status, summary, evidence, nextSteps, blocker }` 交接报告。",
        "## Ralph loops (`@deepseek-ai/dsh-experimental-ralph-bundle`)\n\nStarts a fresh child agent per round with no prior conversation context, passing validated `{ status, summary, evidence, nextSteps, blocker }` handoffs.");
    m.config_schema = {{"max_rounds", "单次调用最大轮数上限", "Max Rounds Ceiling", "单次 Ralph 循环允许启动的最大轮数", "Maximum rounds allowed per ralph invocation", ConfigFieldKind::Int, 64, 1, 256, {}, {}},
                       {"max_handoff_chars", "轮间交接最大字符数", "Max Handoff Chars", "单轮结构化交接 JSON 的最大字符数", "Maximum serialized characters in one round handoff", ConfigFieldKind::Int, 16384, 512, 65536, {}, {}},
                       {"max_result_chars", "最终结果最大字符数", "Max Result Chars", "返回给主智能体的结果文本字符上限", "Maximum characters in the parent-facing result", ConfigFieldKind::Int, 16384, 512, 65536, {}, {}}};
    m.declared_components = {{"tool", "ralph", "Foreground multi-round fresh-subagent handoff loop", true, true, "前台多轮全新子智能体结构化交接循环"},
                             {"command", "/ralph", "Start a bounded Ralph iterative workflow", true, true, "快速发起指定目标的 Ralph 迭代循环"}};
    PluginManager* mgr_ptr = &mgr;
    mgr.registerBuiltin(std::move(m), [mgr_ptr]() { return std::make_unique<RalphPlugin>(mgr_ptr); });
  }
  {
    auto m = makeExpManifest("badge-skill", "@deepseek-ai/dsh-experimental-badge-skill-bundle", "sparkle", false, "DSH 徽章技能", "DSH badge skill",
        "让 Agent 为文档、PR 等产出添加「powered by dsh」徽章。", "Let agents add a “powered by dsh” badge to documents, pull requests, and other outputs.",
        "## DSH 徽章技能\n\n提供官方 `dsh-badge` 技能与标准 Shields.io 徽章代码，用于 README、PR/MR 描述及其他交付物署名。",
        "## DSH badge skill\n\nProvides the official `dsh-badge` skill with linked and unlinked Shields.io Markdown snippets for READMEs, PR/MRs, and deliverables.");
    m.declared_components = {{"skill", "dsh-badge", "Add official powered by dsh badge to READMEs, PRs/MRs, and outputs", true, true, "为文档、PR/MR 与产出物添加官方 powered by dsh 徽章"}};
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<BadgeSkillPlugin>(); });
  }
}

}  // namespace dsh::plugin
