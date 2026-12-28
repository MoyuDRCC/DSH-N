#include "plugin/builtins/builtin_registrars.h"

#include "agent/multi/subagent.h"
#include "base/utf.h"
#include "base/log.h"
#include "llm/auxiliary_model.h"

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
    auto aux_model = ctx.service<llm::AuxiliaryModelService>();
    ThreadPool* pool = ctx.threadPool();

    ctx.on<agent::SessionDisposedNotice>([state](const agent::SessionDisposedNotice& ev) {
      state->disposeSession(ev.session_id);
    });
    ctx.on<agent::SessionEventNotice>([weak_smgr, providers, aux_model, pool, state](const agent::SessionEventNotice& notice) {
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

      pool->post([weak_smgr, providers, aux_model, state, g = std::move(guard), sid, my_gen,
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
        const auto primary = live->options().selection;
        auto selection = aux_model->resolve("session-title", compat::AuxiliaryModelRoute{primary.provider, primary.model});
        if (!selection) {
          DSH_LOG_WARN("session-title", "title skipped: " + selection.error().code + ": " + selection.error().message);
          return;
        }
        const auto& chosen = selection.value();
        auto prov = providers->find(chosen.provider);
        if (!prov) return;

        llm::GenerateRequest req;
        // 辅助路由不继承主对话采样控制；标题默认使用所选模型最低推理等级（未声明等级时保持 off 兼容）。
        req.selection = {chosen.provider, chosen.model, chosen.reasoning_effort.value_or("off"), 96, std::nullopt};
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
    auto m = makeExpManifest("badge-skill", "@deepseek-ai/dsh-experimental-badge-skill-bundle", "sparkle", false, "DSH 徽章技能", "DSH badge skill",
        "让 Agent 为文档、PR 等产出添加「powered by dsh」徽章。", "Let agents add a “powered by dsh” badge to documents, pull requests, and other outputs.",
        "## DSH 徽章技能\n\n提供官方 `dsh-badge` 技能与标准 Shields.io 徽章代码，用于 README、PR/MR 描述及其他交付物署名。",
        "## DSH badge skill\n\nProvides the official `dsh-badge` skill with linked and unlinked Shields.io Markdown snippets for READMEs, PR/MRs, and deliverables.");
    m.declared_components = {{"skill", "dsh-badge", "Add official powered by dsh badge to READMEs, PRs/MRs, and outputs", true, true, "为文档、PR/MR 与产出物添加官方 powered by dsh 徽章"}};
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<BadgeSkillPlugin>(); });
  }
}

}  // namespace dsh::plugin
