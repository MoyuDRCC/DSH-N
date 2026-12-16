#include "ui/state/session_log_ops.h"

#include "agent/session_repair.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "exec/ssh/ssh_config.h"
#include "ui/model/sidebar_search_index.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>

namespace dsh::ui {

namespace {

std::wstring collapseSnippetWide(std::wstring_view src, size_t max_chars) {
  std::wstring out;
  out.reserve(std::min(src.size(), max_chars + 4));
  bool prev_space = true;
  for (wchar_t ch : src) {
    if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') {
      if (!prev_space) {
        out.push_back(L' ');
        prev_space = true;
      }
    } else {
      out.push_back(ch);
      prev_space = false;
    }
    if (out.size() >= max_chars) {
      while (!out.empty() && out.back() == L' ') out.pop_back();
      out += L"…";
      return out;
    }
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  return out;
}

std::wstring normalizePathSlashLowerWide(std::wstring w) {
  for (wchar_t& c : w) {
    if (c == L'\\') c = L'/';
  }
  while (w.size() > 1 && w.back() == L'/') w.pop_back();
#ifdef _WIN32
  return normalizeSearchTextWide(w);
#else
  return w;
#endif
}

}  // namespace

std::string normalizeWorkspacePathKey(std::string p) {
  if (auto ssh_uri = exec::ssh::parseSshWorkspaceUri(p)) {
    std::string host_lower = ssh_uri->host_id;
    for (char& c : host_lower) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return exec::ssh::formatSshWorkspaceUri(host_lower, ssh_uri->remote_path);
  }
  for (char& c : p) {
    if (c == '\\') c = '/';
#ifdef _WIN32
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  }
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  return p;
}

std::wstring formatWorkspaceDisplayLabel(std::string_view cwd_utf8) {
  if (cwd_utf8.empty()) return {};
  if (auto ssh_uri = exec::ssh::parseSshWorkspaceUri(cwd_utf8)) {
    return utf::utf8ToWide(ssh_uri->host_id + ":" + ssh_uri->remote_path);
  }
  std::filesystem::path p(utf::utf8ToWide(cwd_utf8));
  std::wstring name = p.filename().wstring();
  return name.empty() ? utf::utf8ToWide(cwd_utf8) : name;
}

std::wstring formatRelativeAgeText(int64_t modified_ms, bool english, int64_t now_ms) {
  if (modified_ms <= 0) return {};
  const int64_t cur_ms = (now_ms > 0) ? now_ms : nowEpochMs();
  const int64_t diff_sec = std::max<int64_t>(0, (cur_ms - modified_ms) / 1000);
  if (diff_sec < 60) return english ? L"now" : L"刚刚";
  if (diff_sec < 3600) {
    std::wstring s = std::to_wstring(diff_sec / 60);
    s += english ? L"m" : L"分钟";
    return s;
  }
  if (diff_sec < 86400) {
    std::wstring s = std::to_wstring(diff_sec / 3600);
    s += english ? L"h" : L"小时";
    return s;
  }
  if (diff_sec < 86400 * 30) {
    std::wstring s = std::to_wstring(diff_sec / 86400);
    s += english ? L"d" : L"天";
    return s;
  }
  if (diff_sec < 86400 * 365) {
    std::wstring s = std::to_wstring(std::max<int64_t>(1, diff_sec / (86400 * 30)));
    s += english ? L"mo" : L"个月";
    return s;
  }
  std::wstring s = std::to_wstring(diff_sec / (86400 * 365));
  s += english ? L"y" : L"年";
  return s;
}

std::wstring formatAbsoluteDateTimeText(int64_t epoch_ms, bool english) {
  if (epoch_ms <= 0) return {};
  const std::time_t tt = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm local_tm{};
#ifdef _WIN32
  localtime_s(&local_tm, &tt);
#else
  localtime_r(&tt, &local_tm);
#endif
  wchar_t buf[64]{};
  if (english) {
    std::swprintf(buf, std::size(buf), L"%04d-%02d-%02d %02d:%02d",
                  local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                  local_tm.tm_hour, local_tm.tm_min);
  } else {
    std::swprintf(buf, std::size(buf), L"%d年%d月%d日 %02d:%02d",
                  local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                  local_tm.tm_hour, local_tm.tm_min);
  }
  return buf;
}

std::wstring formatAbbreviatedPathText(std::string_view path_utf8) {
  if (path_utf8.empty()) return {};
  // 进程级单次缓存规范化用户主目录（Windows 宽字符 + Unicode 大小写无关前缀匹配）
  static const std::wstring kHomeNorm = []() -> std::wstring {
#ifdef _WIN32
    if (const wchar_t* wh = _wgetenv(L"USERPROFILE"); wh && *wh) {
      return normalizePathSlashLowerWide(wh);
    }
#endif
    if (const char* h = std::getenv("HOME"); h && *h) {
      return normalizePathSlashLowerWide(utf::utf8ToWide(h));
    }
    return {};
  }();

  std::wstring raw = utf::utf8ToWide(path_utf8);
  if (!kHomeNorm.empty()) {
    const std::wstring norm = normalizePathSlashLowerWide(raw);
    if (norm == kHomeNorm) return L"~";
    if (norm.size() > kHomeNorm.size() && norm.starts_with(kHomeNorm) && norm[kHomeNorm.size()] == L'/') {
      std::wstring tail = (raw.size() >= kHomeNorm.size())
                              ? raw.substr(kHomeNorm.size())
                              : norm.substr(kHomeNorm.size());
      for (wchar_t& c : tail) {
        if (c == L'\\') c = L'/';
      }
      if (!tail.empty() && tail.front() != L'/') tail.insert(tail.begin(), L'/');
      return L"~" + tail;
    }
  }
  return raw;
}

void hydrateColdTitlesAsync(
    ThreadPool& pool,
    std::shared_ptr<compat::SessionStore> session_store,
    std::shared_ptr<compat::WorkspaceStore> workspace_store,
    std::vector<std::pair<std::string, std::filesystem::path>> pending,
    std::stop_token stop,
    std::function<void(std::vector<ColdSessionMeta>)> on_batch) {
  (void)workspace_store;
  if (pending.empty()) return;
  pool.post([session_store = std::move(session_store),
             pending = std::move(pending),
             stop,
             on_batch = std::move(on_batch)]() {
    std::vector<ColdSessionMeta> resolved;
    resolved.reserve(32);
    auto flushBatch = [&]() {
      if (resolved.empty() || !on_batch) return;
      auto batch = std::move(resolved);
      resolved.clear();
      on_batch(std::move(batch));
    };

    for (const auto& [id, log_path] : pending) {
      if (stop.stop_requested()) return;
      const auto preview = session_store->readListPreview(log_path);
      ColdSessionMeta meta;
      meta.id = id;
      if (!preview.title.empty()) {
        meta.title = utf::utf8ToWide(preview.title);
      }
      meta.blank = !preview.has_turn_start;
      meta.last_prompt_at_ms = preview.last_prompt_at_ms;
      resolved.push_back(std::move(meta));
      if (resolved.size() >= 24) flushBatch();
    }
    flushBatch();
  });
}

void searchSessionContentsAsync(
    ThreadPool& pool,
    std::shared_ptr<compat::SessionStore> session_store,
    std::wstring query_w,
    std::vector<std::pair<std::string, std::filesystem::path>> candidates,
    std::stop_token stop,
    std::function<void(std::vector<std::pair<std::string, std::wstring>>)> on_batch,
    std::function<void(bool has_more)> on_done,
    size_t max_matches) {
  // 复用共享归一化分词器，支持跨事件会话级多词 AND 全文检索
  std::vector<std::wstring> tokens = tokenizeSearchQueryWide(query_w);
  if (tokens.empty() || candidates.empty() || max_matches == 0) {
    if (on_done) on_done(false);
    return;
  }

  pool.post([session_store = std::move(session_store),
             tokens = std::move(tokens),
             candidates = std::move(candidates),
             stop,
             on_batch = std::move(on_batch),
             on_done = std::move(on_done),
             max_matches]() {
    size_t matched_count = 0;
    bool has_more = false;
    std::vector<std::pair<std::string, std::wstring>> batch;
    batch.reserve(16);
    int64_t last_flush_ms = nowEpochMs();
    auto flushBatch = [&]() {
      if (batch.empty() || !on_batch) return;
      auto out = std::move(batch);
      batch.clear();
      last_flush_ms = nowEpochMs();
      on_batch(std::move(out));
    };

    std::vector<uint8_t> tok_hits(tokens.size(), 0u);
    for (const auto& [id, log_path] : candidates) {
      if (stop.stop_requested()) return;
      std::fill(tok_hits.begin(), tok_hits.end(), 0u);
      size_t remaining = tokens.size();
      std::wstring matched_snippet;

      // 在单个文本段中累计多词命中状态，并捕获首个命中点附近的上下文摘要
      auto inspectText = [&](const std::string& raw) -> bool {
        if (stop.stop_requested()) return false;
        if (raw.empty()) return true;
        const std::wstring wraw = utf::utf8ToWide(utf::capUtf8Prefix(raw, 16384));
        const std::wstring wlow = normalizeSearchTextWide(wraw);
        size_t first_pos = std::wstring::npos;
        for (size_t ti = 0; ti < tokens.size(); ++ti) {
          if (tok_hits[ti]) continue;
          const size_t p = wlow.find(tokens[ti]);
          if (p != std::wstring::npos) {
            tok_hits[ti] = 1u;
            --remaining;
            if (first_pos == std::wstring::npos || p < first_pos) first_pos = p;
          }
        }
        if (matched_snippet.empty() && first_pos != std::wstring::npos) {
          // 兼容 LCMAP_HALFWIDTH 对全角浊音假名等字符的变长展开，防止下标越界或摘要错位
          const std::wstring_view snippet_src =
              (wraw.size() == wlow.size()) ? std::wstring_view(wraw) : std::wstring_view(wlow);
          size_t start = first_pos > 14 ? (first_pos - 14) : 0;
          start = std::min(start, snippet_src.size());
          if (start < snippet_src.size() && (snippet_src[start] & 0xFC00u) == 0xDC00u && start > 0) --start;
          matched_snippet = collapseSnippetWide(snippet_src.substr(start), 52);
        }
        return remaining > 0;
      };

      (void)session_store->scanSession(log_path, [&](compat::SessionEvent&& ev) -> bool {
        if (stop.stop_requested()) return false;
        if (ev.type != "user/message" && ev.type != "assistant/message") return true;
        if (!ev.data.is_object()) return true;
        if (ev.data.contains("text") && ev.data["text"].is_string()) {
          if (!inspectText(ev.data["text"].get_ref<const std::string&>())) return false;
        }
        const nlohmann::json* cptr =
            (ev.data.contains("message") && ev.data["message"].is_object() && ev.data["message"].contains("content"))
                ? &ev.data["message"]["content"]
                : (ev.data.contains("content") ? &ev.data["content"] : nullptr);
        if (!cptr) return true;
        if (cptr->is_string()) {
          return inspectText(cptr->get_ref<const std::string&>());
        }
        if (cptr->is_array()) {
          for (const auto& blk : *cptr) {
            if (stop.stop_requested()) return false;
            if (!blk.is_object() || blk.value("type", std::string{}) != "text") continue;
            if (!blk.contains("text") || !blk["text"].is_string()) continue;
            if (!inspectText(blk["text"].get_ref<const std::string&>())) return false;
          }
        }
        return true;
      });

      if (stop.stop_requested()) return;
      if (remaining == 0 && !matched_snippet.empty()) {
        if (matched_count >= max_matches) {
          has_more = true;
          break;
        }
        ++matched_count;
        batch.emplace_back(id, std::move(matched_snippet));
        if (batch.size() >= 12 || (nowEpochMs() - last_flush_ms) >= 40) {
          flushBatch();
        }
      }
    }
    flushBatch();
    if (on_done && !stop.stop_requested()) {
      on_done(has_more);
    }
  });
}

std::string expandReferencedSessionsInPrompt(
    compat::SessionStore& session_store,
    const std::string& prompt_utf8,
    const std::vector<ReferencedSessionTarget>& targets,
    size_t max_bytes_per_session) {
  if (targets.empty() || prompt_utf8.find("@session:") == std::string::npos) {
    return prompt_utf8;
  }

  std::string block;
  size_t resolved_count = 0;
  for (const auto& t : targets) {
    if (t.session_id.empty() || t.log_path.empty()) continue;
    auto loaded = session_store.readSession(t.log_path);
    if (!loaded) continue;

    // 抽取近期对话中的用户提问与助手文本回复，倒序收集至预算上限后恢复正序
    std::vector<std::string> turns;
    size_t budget = 0;
    for (auto it = loaded.value().events.rbegin(); it != loaded.value().events.rend(); ++it) {
      const auto& ev = *it;
      if ((ev.type != "user/message" && ev.type != "assistant/message") || !ev.data.is_object()) continue;
      std::string text;
      if (ev.data.contains("text") && ev.data["text"].is_string()) {
        text = ev.data["text"].get<std::string>();
      } else if (ev.data.contains("content") && ev.data["content"].is_string()) {
        text = ev.data["content"].get<std::string>();
      } else if (ev.data.contains("message") && ev.data["message"].is_object() &&
                 ev.data["message"].contains("content") && ev.data["message"]["content"].is_array()) {
        for (const auto& part : ev.data["message"]["content"]) {
          if (part.is_object() && part.value("type", "") == "text" && part.contains("text") && part["text"].is_string()) {
            if (!text.empty()) text.push_back('\n');
            text += part["text"].get<std::string>();
          }
        }
      }
      if (text.empty()) continue;
      if (text.size() > 2400) text = utf::truncateUtf8Safe(text, 2400, "…");
      std::string line = (ev.type == "user/message" ? "User: " : "Assistant: ") + text;
      if (budget + line.size() > max_bytes_per_session && !turns.empty()) break;
      budget += line.size();
      turns.push_back(std::move(line));
    }
    if (turns.empty()) continue;
    std::reverse(turns.begin(), turns.end());

    if (resolved_count == 0) {
      block += "<referenced-sessions>\n";
    }
    block += "<session id=\"" + t.session_id + "\" title=\"" + t.title_utf8 + "\">\n";
    for (const auto& ln : turns) {
      block += ln;
      block.push_back('\n');
    }
    block += "</session>\n";
    ++resolved_count;
  }

  if (resolved_count == 0) return prompt_utf8;
  block += "</referenced-sessions>\n\n";
  return block + prompt_utf8;
}

Result<ForkSessionResult> createForkedSessionOnDisk(
    compat::SessionStore& session_store,
    compat::WorkspaceStore& workspace_store,
    const std::filesystem::path& dsh_home,
    const std::string& parent_id,
    const std::filesystem::path& src_log_path,
    const std::string& cwd_utf8,
    const std::wstring& base_title,
    uint64_t end_seq,
    int turn_num,
    bool english,
    bool cut_before_last_turn,
    std::string origin_override) {
  auto src_loaded = session_store.readSession(src_log_path);
  if (!src_loaded || src_loaded.value().events.empty()) {
    return Error::make(ErrorDomain::Internal, "EMPTY_SOURCE_SESSION",
                       english ? "No session history available to fork" : "当前会话尚无历史事件可分叉");
  }
  if (origin_override == "side") {
    const auto& src_origin = src_loaded.value().header.origin;
    if (compat::isSubagentOrigin(src_origin)) {
      return Error::make(ErrorDomain::Internal, "SIDE_SOURCE_REFUSED",
                         english ? "A subagent session cannot start a side chat" : "子智能体会话不能发起侧边对话");
    }
    if (compat::isSideOrigin(src_origin)) {
      return Error::make(ErrorDomain::Internal, "SIDE_SOURCE_REFUSED",
                         english ? "Side chats cannot be nested" : "侧边对话不支持再次嵌套分支");
    }
    const bool has_started_turn = std::any_of(
        src_loaded.value().events.begin(), src_loaded.value().events.end(),
        [](const compat::SessionEvent& e) { return e.type == "turn/start"; });
    if (!has_started_turn) {
      return Error::make(ErrorDomain::Internal, "EMPTY_SOURCE_SESSION",
                         english ? "Start a conversation before opening a side chat" : "请先开始对话后再使用 /side 侧边对话");
    }
  }
  const auto& events_copy = src_loaded.value().events;
  uint64_t cut_count = events_copy.size();
  if (cut_before_last_turn) {
    int seen_turns = 0;
    size_t last_turn_idx = 0;
    for (size_t i = 0; i < events_copy.size(); ++i) {
      if (events_copy[i].type == "turn/start") {
        ++seen_turns;
        last_turn_idx = i;
      }
    }
    if (seen_turns < 2 || last_turn_idx == 0) {
      return Error::make(ErrorDomain::Internal, "SINGLE_TURN_SESSION",
                         "Session has fewer than two turns");
    }
    cut_count = last_turn_idx;
    turn_num = seen_turns - 1;
  } else if (end_seq != UINT64_MAX) {
    cut_count = 0;
    for (size_t i = 0; i < events_copy.size(); ++i) {
      if (events_copy[i].seq <= end_seq) cut_count = i + 1;
      else break;
    }
    if (cut_count == 0) cut_count = events_copy.size();
  }

  compat::SessionHeader h;
  h.id = "session-" + crypto::randomUuidV4();
  h.created_at_ms = nowEpochMs();
  h.cwd = cwd_utf8;
  h.is_seeded = true;
  // 零拷贝按切点前缀折叠源会话头部与 agent-preset/selected，确保分支与侧边对话继承真实生效预设
  const auto prefix_span =
      std::span<const compat::SessionEvent>(events_copy).first(std::min(cut_count, events_copy.size()));
  const auto src_preset_state = compat::resolveSessionPresetState(src_loaded.value().header, prefix_span);
  h.agent_preset = !src_preset_state.recorded_preset.empty()
                       ? std::optional<std::string>(src_preset_state.recorded_preset)
                       : src_loaded.value().header.agent_preset;
  if (!parent_id.empty()) h.parent_session = parent_id;
  if (!origin_override.empty()) h.origin = origin_override;

  auto seed_events = compat::SessionStore::buildForkSeed(events_copy, cut_count, h.created_at_ms);
  // 若源会话切点位于开放轮次或未闭合压缩内，统一在 session/end-seed 后补齐 V4 收口事件，确保新分支可直接续跑
  auto closers = agent::computeInterruptedTurnClosers(
      seed_events, static_cast<compat::SessionSeq>(seed_events.size()), h.created_at_ms);
  for (auto& ce : closers) {
    seed_events.push_back(std::move(ce));
  }
  src_loaded.value().events.clear();
  src_loaded.value().events.shrink_to_fit();

  auto created = session_store.createSession(h, seed_events);
  if (!created) return created.error();

  (void)workspace_store;
  const std::wstring suffix =
      (origin_override == "side")
          ? (english ? L" (side)" : L" (侧边)")
          : (turn_num > 0
                 ? (english ? (L" (Turn " + std::to_wstring(turn_num) + L" fork)")
                            : (L" (第" + std::to_wstring(turn_num) + L"轮分支)"))
                 : (english ? L" (fork)" : L" (分支)"));
  const std::wstring fork_title = base_title + suffix;
  compat::SessionEvent title_ev;
  title_ev.seq = created.value().nextSeq();
  title_ev.type = "session/title";
  title_ev.time_ms = h.created_at_ms;
  title_ev.data = {
      {"title", utf::wideToUtf8(fork_title)},
      {"messageSeqs", nlohmann::json::array()},
      {"source", {{"kind", "user"}}},
  };
  (void)created.value().appendEvents({title_ev});

  ForkSessionResult out;
  out.row.id = h.id;
  out.row.title = fork_title;
  out.row.cwd = cwd_utf8;
  out.row.agent_preset = h.agent_preset.value_or("standard");
  out.row.parent_session_id = parent_id;
  out.row.origin = origin_override;
  out.row.is_seeded = true;
  out.row.title_hydrated = true;
  out.row.workspace_label = formatWorkspaceDisplayLabel(cwd_utf8);
  if (out.row.workspace_label.empty()) out.row.workspace_label = utf::utf8ToWide(cwd_utf8);
  out.row.log_path = compat::generationLogPath(dsh_home / "sessions", h.cwd, h.id, 4);
  out.row.created_ms = h.created_at_ms;
  out.row.modified_ms = h.created_at_ms;
  out.seed_events = std::move(seed_events);
  return out;
}

}  // namespace dsh::ui
