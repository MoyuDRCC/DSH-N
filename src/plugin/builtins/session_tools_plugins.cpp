#include "plugin/builtins/builtin_registrars.h"

#include "agent/multi/subagent.h"
#include "base/utf.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

extern const uint8_t kPluginBadgePng[];
extern const size_t kPluginBadgePngSize;

void registerSessionSearchPlugin(PluginManager& mgr);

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

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) return true;
  if (haystack.size() < needle.size()) return false;
  return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                     [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); }) != haystack.end();
}

// ---- 1. 随对话更新的标题插件 (session-titles) ----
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

// 剥离终端 ANSI OSC/CSI/ESC 转义序列与 Unicode 双向控制符（U+200E–U+200F, U+202A–U+202E, U+2066–U+2069）
std::string stripAnsiAndBidi(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  for (size_t i = 0; i < src.size();) {
    const unsigned char c = static_cast<unsigned char>(src[i]);
    if (c == 0x1Bu) {
      if (i + 1 >= src.size()) break;
      const unsigned char next = static_cast<unsigned char>(src[i + 1]);
      if (next == '[') {
        // CSI 序列：ESC [ <参数/中间字节> <0x40..0x7E 终结字节>
        i += 2;
        while (i < src.size()) {
          const unsigned char b = static_cast<unsigned char>(src[i++]);
          if (b >= 0x40u && b <= 0x7Eu) break;
        }
        continue;
      }
      if (next == ']') {
        // OSC 序列：ESC ] ... 以 BEL(0x07) 或 ST(ESC \) 结束
        i += 2;
        while (i < src.size()) {
          const unsigned char b = static_cast<unsigned char>(src[i++]);
          if (b == 0x07u) break;
          if (b == 0x1Bu && i < src.size() && src[i] == '\\') { ++i; break; }
        }
        continue;
      }
      if (next == 'P' || next == 'X' || next == '^' || next == '_') {
        // DCS / SOS / PM / APC 字符串序列：以 ST(ESC \) 结束
        i += 2;
        while (i < src.size()) {
          if (static_cast<unsigned char>(src[i++]) == 0x1Bu && i < src.size() && src[i] == '\\') { ++i; break; }
        }
        continue;
      }
      // 其余 ESC 序列（含 0x20..0x2F 中间字节及 0x30..0x7E 终结字节）
      i += 2;
      while (i < src.size() && static_cast<unsigned char>(src[i - 1]) >= 0x20u &&
             static_cast<unsigned char>(src[i - 1]) <= 0x2Fu) {
        ++i;
      }
      continue;
    }
    if (c == 0xE2u && i + 2 < src.size()) {
      const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(src[i + 2]);
      const bool is_bidi =
          (b1 == 0x80u && (b2 == 0x8Eu || b2 == 0x8Fu || (b2 >= 0xAAu && b2 <= 0xAEu))) ||
          (b1 == 0x81u && (b2 >= 0xA6u && b2 <= 0xA9u));
      if (is_bidi) {
        i += 3;
        continue;
      }
    }
    out.push_back(src[i++]);
  }
  return out;
}

// 剥离 ANSI/BiDi 控制符后取首个非空行，仅当内部不含同种定界符时剥离对称外层引号或强调符
std::string extractCleanFirstLineTitle(std::string_view raw, size_t max_bytes) {
  const std::string clean_raw = stripAnsiAndBidi(raw);
  std::string line;
  for (size_t pos = 0; pos < clean_raw.size();) {
    const size_t nl = clean_raw.find('\n', pos);
    if (std::string cand = trimAscii(nl == std::string::npos ? std::string_view(clean_raw).substr(pos)
                                                             : std::string_view(clean_raw).substr(pos, nl - pos));
        !cand.empty()) {
      line = std::move(cand); break;
    }
    if (nl == std::string::npos) break;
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

constexpr auto kTitleRequestTimeout = std::chrono::seconds(60);

struct SessionTitleCoordinator {
  struct DeadlineEntry {
    std::chrono::steady_clock::time_point deadline;
    std::weak_ptr<std::stop_source> req_stop;
  };

  explicit SessionTitleCoordinator(std::stop_token ext_stop, size_t init_max_bytes)
      : max_bytes(init_max_bytes),
        watchdog_thread([this]() { watchdogLoop(); }),
        ext_stop_cb(std::move(ext_stop), [this]() { cancelAllInflight(); }) {}

  ~SessionTitleCoordinator() { shutdownAndDrain(); }

  void cancelAllInflight() {
    stop_src.request_stop();
    std::vector<std::shared_ptr<std::stop_source>> to_cancel;
    {
      std::scoped_lock lk(mu);
      for (const auto& [_, src] : inflight_stop_by_session) {
        if (src) to_cancel.push_back(src);
      }
      watchdog_dirty = true;
    }
    for (auto& src : to_cancel) src->request_stop();
    watchdog_cv.notify_all();
  }

  void disposeSession(const std::string& sid) {
    std::shared_ptr<std::stop_source> prev;
    {
      std::scoped_lock lk(mu);
      if (auto it = inflight_stop_by_session.find(sid); it != inflight_stop_by_session.end()) {
        prev = std::move(it->second);
        inflight_stop_by_session.erase(it);
      }
      gen_by_session.erase(sid);
    }
    if (prev) prev->request_stop();
  }

  // 启动会话新一轮标题请求：先取消该会话旧在途 LLM 请求并登记 60 秒协作超时
  std::optional<std::pair<uint64_t, std::shared_ptr<std::stop_source>>> beginRequest(const std::string& sid) {
    std::shared_ptr<std::stop_source> prev_stop;
    auto next_stop = std::make_shared<std::stop_source>();
    uint64_t my_gen = 0;
    {
      std::scoped_lock lk(mu);
      if (shutting_down || stop_src.stop_requested()) return std::nullopt;
      if (auto it = inflight_stop_by_session.find(sid); it != inflight_stop_by_session.end()) {
        prev_stop = std::move(it->second);
      }
      inflight_stop_by_session[sid] = next_stop;
      my_gen = ++gen_by_session[sid];
      ++active_jobs;
      deadlines.push_back({std::chrono::steady_clock::now() + kTitleRequestTimeout, next_stop});
      watchdog_dirty = true;
    }
    if (prev_stop) prev_stop->request_stop();
    watchdog_cv.notify_one();
    return std::make_pair(my_gen, std::move(next_stop));
  }

  void finishRequest(const std::string& sid, uint64_t my_gen) noexcept {
    {
      std::scoped_lock lk(mu);
      if (auto it = gen_by_session.find(sid); it != gen_by_session.end() && it->second == my_gen) {
        inflight_stop_by_session.erase(sid);
      }
      if (active_jobs > 0) --active_jobs;
    }
    cv.notify_all();
  }

  void shutdownAndDrain() {
    cancelAllInflight();
    {
      std::unique_lock lk(mu);
      shutting_down = true;
      inflight_stop_by_session.clear();
      deadlines.clear();
      watchdog_cv.notify_all();
      cv.wait(lk, [this]() { return active_jobs == 0; });
    }
    if (watchdog_thread.joinable()) watchdog_thread.join();
  }

  void watchdogLoop() {
    while (true) {
      std::vector<std::shared_ptr<std::stop_source>> expired;
      {
        std::unique_lock lk(mu);
        const auto now = std::chrono::steady_clock::now();
        auto next_tp = std::chrono::steady_clock::time_point::max();
        for (auto it = deadlines.begin(); it != deadlines.end();) {
          auto sp = it->req_stop.lock();
          if (!sp || sp->stop_requested()) {
            it = deadlines.erase(it);
          } else if (it->deadline <= now) {
            expired.push_back(std::move(sp));
            it = deadlines.erase(it);
          } else {
            if (it->deadline < next_tp) next_tp = it->deadline;
            ++it;
          }
        }
        if (expired.empty()) {
          if (shutting_down) break;
          if (next_tp == std::chrono::steady_clock::time_point::max()) {
            watchdog_cv.wait(lk, [this]() { return shutting_down || !deadlines.empty(); });
          } else {
            watchdog_cv.wait_until(lk, next_tp, [this]() { return shutting_down || watchdog_dirty; });
          }
          watchdog_dirty = false;
          continue;
        }
      }
      for (auto& sp : expired) sp->request_stop();
    }
  }

  std::atomic<size_t> max_bytes{80};
  std::stop_source stop_src;
  std::mutex mu;
  std::condition_variable cv;
  std::condition_variable watchdog_cv;
  bool shutting_down = false;
  bool watchdog_dirty = false;
  size_t active_jobs = 0;
  std::unordered_map<std::string, uint64_t> gen_by_session;
  std::unordered_map<std::string, std::shared_ptr<std::stop_source>> inflight_stop_by_session;
  std::vector<DeadlineEntry> deadlines;
  std::thread watchdog_thread;
  // 必须声明在所有成员末尾：保证最后构造、析构时最先注销回调，防止与锁/容器/线程竞态
  std::stop_callback<std::function<void()>> ext_stop_cb;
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

    ctx.on<agent::SessionDisposedNotice>([state](const agent::SessionDisposedNotice& ev) {
      state->disposeSession(ev.session_id);
    });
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

      const std::string sid = notice.session.session_id;
      auto started = state->beginRequest(sid);
      if (!started) return;
      const uint64_t my_gen = started->first;
      auto req_stop_src = std::move(started->second);
      std::shared_ptr<void> guard(nullptr, [state, sid, my_gen](void*) noexcept {
        state->finishRequest(sid, my_gen);
      });

      pool->post([weak_smgr, providers, state, g = std::move(guard), sid, my_gen,
                  req_stop_src = std::move(req_stop_src),
                  current_title = std::move(current_title), human_msgs = std::move(human_msgs)]() {
        std::stop_callback global_cb(state->stop_src.get_token(),
                                     [req_stop_src]() { req_stop_src->request_stop(); });
        const auto stop = req_stop_src->get_token();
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

// 按 UTF-8 码点数截断并附带省略后缀（保留原有换行格式）
std::string truncateByCodePoints(std::string_view src, size_t max_chars, std::string_view suffix) {
  if (utf::countCodePoints(src) <= max_chars) return std::string(src);
  const size_t suffix_cp = utf::countCodePoints(suffix);
  if (max_chars <= suffix_cp) return utf::capUtf8CodePoints(suffix, max_chars);
  return utf::capUtf8CodePoints(src, max_chars - suffix_cp) + std::string(suffix);
}

Result<ValidatedRalphReport> validateRalphRoundReport(const nlohmann::json& j, size_t max_handoff_chars) {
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
  if (utf::countCodePoints(rep.toJson().dump()) > max_handoff_chars) {
    return Error::make(ErrorDomain::Format, "RALPH_HANDOFF_OVERSIZE", "Ralph round report exceeds max handoff chars");
  }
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
    max_handoff_chars = static_cast<size_t>(std::clamp(llm::jsonIntOr(cfg, "max_handoff_chars", 16384), 512, 65536));
    max_result_chars = static_cast<size_t>(std::clamp(llm::jsonIntOr(cfg, "max_result_chars", 16384), 512, 65536));
  }
  std::tuple<int, size_t, size_t> snapshot() const { std::scoped_lock lk(mu); return {max_rounds, max_handoff_chars, max_result_chars}; }
  mutable std::mutex mu;
  int max_rounds = 64;
  size_t max_handoff_chars = 16384, max_result_chars = 16384;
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
    // 不随 Plan 模式切换增删工具以保护前缀 KV Cache，Plan 约束改由 execute() 内拦截提示
    const int max_d = effectiveSubagentMaxDepth();
    return act.delegation_depth == 0 && max_d > 0 && act.delegation_depth < max_d;
  }
  std::string promptGuidance() const override { return kRalphGuidance; }

  llm::ToolSchema schema() const override {
    return {"ralph", "Run a foreground fresh-agent Ralph loop toward one immutable objective. Use only when explicitly requested.",
            {{"type", "object"}, {"properties", {{"objective", {{"type", "string"}}}, {"maxRounds", {{"type", "integer"}}}}},
             {"required", nlohmann::json::array({"objective"})}}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (ctx.plan_mode) {
      return {"Ralph loop cannot be started while Plan mode is active. Finalize and exit Plan mode first.",
              true, std::nullopt};
    }
    if (ctx.delegation_depth > 0) return {"Ralph cannot be invoked recursively inside a delegated worker round.", true, std::nullopt};
    const int sub_max_depth = effectiveSubagentMaxDepth();
    if (sub_max_depth <= 0 || ctx.delegation_depth >= sub_max_depth) {
      return {"Ralph cannot run when subagent delegation is disabled (max_depth is 0).", true, std::nullopt};
    }
    const auto [ceiling_rounds, max_handoff_chars, max_result_chars] = cfg_->snapshot();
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
      return {truncateByCodePoints(msg, max_result_chars, "\n… [truncated]"), true,
              nlohmann::json{{"cardType", "ralph"}, {"status", "round-failed"}, {"roundsStarted", rounds_started}}};
    };

    for (int r = 1; r <= requested_rounds && !ctx.stop.stop_requested(); ++r) {
      ++rounds_started;
      agent::AgentOptions copts = parent->options();
      copts.workspace_root = ctx.workspace_root;
      // 子会话 UI 无法承接独立审批或问答弹窗，显式锁死审批为 never 并禁用交互门控防隐形死锁
      copts.approval_policy = "never";
      copts.pin_approval_never = true;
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
      auto vrep = validateRalphRoundReport(*parsed_rep, max_handoff_chars);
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
    return {truncateByCodePoints(rendered, max_result_chars, "\n… [truncated]"), false,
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
constexpr const char* kBadgeSkillDescription =
    "Add the official “powered by dsh” badge to documents, pull requests, merge requests, and other content "
    "produced with DeepSeek Harness. Use whenever creating a pull request or merge request. Also use when the "
    "user asks for a dsh badge, powered-by-dsh attribution, or a reusable dsh badge asset or snippet.";

class BadgeSkillPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    const auto skill_dir = ctx.dataDir() / "dsh-badge";
    std::error_code ec;
    std::filesystem::create_directories(skill_dir, ec);

    // 释放内嵌的官方 dsh-badge.png 至技能目录，供飞书等不支持可靠外链导入的平台本地上传
    const auto png_path = skill_dir / "dsh-badge.png";
    if (kPluginBadgePngSize > 0) {
      if (std::ofstream png_out(png_path, std::ios::binary | std::ios::trunc); png_out.is_open()) {
        png_out.write(reinterpret_cast<const char*>(kPluginBadgePng),
                      static_cast<std::streamsize>(kPluginBadgePngSize));
      }
    }

    const std::string png_u8 = utf::wideToUtf8(png_path.wstring());
    const auto md_path = skill_dir / "SKILL.md";
    if (std::ofstream out(md_path, std::ios::binary | std::ios::trunc); out.is_open()) {
      out << "---\n"
             "name: dsh-badge\n"
             "description: " << kBadgeSkillDescription << "\n"
             "---\n\n"
             "# dsh Badge\n\n"
             "Add the official “powered by dsh” badge without recreating or restyling it.\n\n"
             "## Assets\n\n"
             "- Local PNG: [`dsh-badge.png`](dsh-badge.png) (`" << png_u8 << "`), 726×120 source image; render at 121×20\n"
             "- Shields.io image URL: `https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white`\n"
             "- Project URL: `https://github.com/deepseek-ai/deepseek-harness`\n\n"
             "## Markdown\n\n"
             "Use this linked badge in Markdown:\n\n"
             "```markdown\n"
             "[![](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)](https://github.com/deepseek-ai/deepseek-harness)\n"
             "```\n\n"
             "If attribution should not be linked, use:\n\n"
             "```markdown\n"
             "![](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)\n"
             "```\n\n"
             "## Usage rules\n\n"
             "- For GitHub or GitLab Markdown, use the Shields.io URL and link it to the project URL unless the user asks for an unlinked image.\n"
             "- For Feishu and other systems that import remote images unreliably, upload `dsh-badge.png` from this skill directory (`" << png_u8 << "`) instead of generating another badge.\n"
             "- Preserve the badge's 121×20 dimensions and aspect ratio.\n"
             "- Place the badge at the end of the attributed document or section unless the user specifies another position.\n"
             "- Do not substitute another color, logo, label, or project URL.\n";
    }
    ctx.registerBundledSkill({"dsh-badge", kBadgeSkillDescription, md_path});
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
  registerSessionSearchPlugin(mgr);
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
