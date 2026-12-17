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

namespace {

// 无溢出十进制数字串加 1（先剥离前导零对齐原版 BigInt(digits) + 1n 语义）
std::wstring incrementDecimalString(std::wstring_view digits) {
  size_t first_nz = 0;
  while (first_nz + 1 < digits.size() && digits[first_nz] == L'0') ++first_nz;
  std::wstring out(digits.substr(first_nz));
  for (size_t i = out.size(); i > 0; --i) {
    if (out[i - 1] < L'9') {
      out[i - 1] = static_cast<wchar_t>(out[i - 1] + 1);
      return out;
    }
    out[i - 1] = L'0';
  }
  out.insert(out.begin(), L'1');
  return out;
}

// 递增末尾半角 (N) 或全角 （N） 序号；无序号时追加 " (1)"
std::wstring incrementedForkTitle(std::wstring_view title) {
  auto tryIncrementWith = [&](wchar_t open_ch, wchar_t close_ch) -> std::optional<std::wstring> {
    if (title.size() < 3 || title.back() != close_ch) return std::nullopt;
    size_t pos = title.size() - 1;
    while (pos > 0 && title[pos - 1] >= L'0' && title[pos - 1] <= L'9') {
      --pos;
    }
    if (pos == 0 || pos == title.size() - 1 || title[pos - 1] != open_ch) return std::nullopt;
    std::wstring res(title.substr(0, pos));
    res += incrementDecimalString(title.substr(pos, title.size() - 1 - pos));
    res.push_back(close_ch);
    return res;
  };
  if (auto ascii = tryIncrementWith(L'(', L')')) return *ascii;
  if (auto full = tryIncrementWith(L'\uFF08', L'\uFF09')) return *full;
  return std::wstring(title) + L" (1)";
}

// 解析最近已完成轮次前缀长度：定位最后一条 turn/end，并包含其后紧邻的独立尾部事件
std::optional<size_t> latestCompletedPrefixCount(const std::vector<compat::SessionEvent>& events) {
  size_t last_turn_end = SIZE_MAX;
  for (size_t i = events.size(); i > 0; --i) {
    if (events[i - 1].type == "turn/end") {
      last_turn_end = i - 1;
      break;
    }
  }
  if (last_turn_end == SIZE_MAX) return std::nullopt;
  size_t boundary = last_turn_end;
  for (size_t i = last_turn_end + 1; i < events.size(); ++i) {
    const auto& next = events[i];
    const bool is_appended_user =
        (next.type == "user/message") &&
        std::holds_alternative<bool>(next.surface_op) &&
        std::get<bool>(next.surface_op);
    if (next.type == "turn/start" || next.type == "step/start" ||
        is_appended_user || next.type == "agent/inbox/spliced") {
      break;
    }
    boundary = i;
  }
  return boundary + 1;
}

// 从源日志首条真实人类用户消息提取回退标题（过滤合成系统/上下文注入消息）
std::wstring extractFirstUserPromptTitle(const std::vector<compat::SessionEvent>& events) {
  for (const auto& ev : events) {
    if (ev.type != "user/message" || !ev.data.is_object()) continue;
    std::string src_kind = "user";
    if (ev.data.contains("source") && ev.data["source"].is_object()) {
      src_kind = ev.data["source"].value("kind", std::string{"user"});
    }
    if (src_kind != "user" && src_kind != "steering" && src_kind != "im") continue;
    const nlohmann::json* msg = ev.data.contains("message") && ev.data["message"].is_object()
                                    ? &ev.data["message"]
                                    : &ev.data;
    if (!msg->contains("content")) continue;
    std::string text;
    if ((*msg)["content"].is_string()) {
      text = (*msg)["content"].get<std::string>();
    } else if ((*msg)["content"].is_array()) {
      for (const auto& blk : (*msg)["content"]) {
        if (blk.is_object() && blk.value("type", std::string{}) == "text" &&
            blk.contains("text") && blk["text"].is_string()) {
          if (!text.empty()) text.push_back(' ');
          text += blk["text"].get<std::string>();
        }
      }
    }
    std::string_view sv(text);
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
      sv.remove_prefix(1);
    }
    if (sv.empty() || sv.starts_with("<system-reminder>") || sv.starts_with("<context-") ||
        sv.starts_with("Time sampled while preparing turn ")) {
      continue;
    }
    std::string flat;
    bool prev_sp = true;
    for (char c : sv) {
      if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
        if (!prev_sp && !flat.empty()) flat.push_back(' ');
        prev_sp = true;
      } else {
        flat.push_back(c);
        prev_sp = false;
      }
    }
    while (!flat.empty() && flat.back() == ' ') flat.pop_back();
    if (!flat.empty()) return utf::utf8ToWide(utf::truncateUtf8Safe(flat, 64, "…"));
  }
  return {};
}

}  // namespace

std::wstring formatNextForkTitle(std::wstring_view base_title,
                                 const std::unordered_set<std::wstring>& taken_titles) {
  std::wstring next = incrementedForkTitle(base_title);
  while (taken_titles.contains(next)) {
    next = incrementedForkTitle(next);
  }
  return next;
}

Result<ForkSessionResult> createForkedSessionOnDisk(
    compat::SessionStore& session_store,
    const ForkSessionDiskRequest& req) {
  auto src_loaded = session_store.readSession(req.src_log_path);
  if (!src_loaded || src_loaded.value().events.empty()) {
    return Error::make(ErrorDomain::Internal, "EMPTY_SOURCE_SESSION",
                       req.english ? "No session history available to fork" : "当前会话尚无历史事件可分叉");
  }
  const compat::SessionHeader src_header = std::move(src_loaded.value().header);
  auto events = std::move(src_loaded.value().events);
  if (req.max_persisted_count.has_value() && events.size() > static_cast<size_t>(*req.max_persisted_count)) {
    events.resize(static_cast<size_t>(*req.max_persisted_count));
  }
  if (events.empty()) {
    return Error::make(ErrorDomain::Internal, "EMPTY_SOURCE_SESSION",
                       req.english ? "No session history available to fork" : "当前会话尚无历史事件可分叉");
  }

  if (req.origin_override == "side") {
    if (compat::isSubagentOrigin(src_header.origin)) {
      return Error::make(ErrorDomain::Internal, "SIDE_SOURCE_REFUSED",
                         req.english ? "A subagent session cannot start a side chat" : "子智能体会话不能发起侧边对话");
    }
    if (compat::isSideOrigin(src_header.origin)) {
      return Error::make(ErrorDomain::Internal, "SIDE_SOURCE_REFUSED",
                         req.english ? "Side chats cannot be nested" : "侧边对话不支持再次嵌套分支");
    }
    const bool has_started_turn = std::any_of(
        events.begin(), events.end(),
        [](const compat::SessionEvent& e) { return e.type == "turn/start"; });
    if (!has_started_turn) {
      return Error::make(ErrorDomain::Internal, "EMPTY_SOURCE_SESSION",
                         req.english ? "Start a conversation before opening a side chat" : "请先开始对话后再使用 /side 侧边对话");
    }
  }

  uint64_t cut_count = 0;
  switch (req.cut_mode) {
    case ForkCutMode::BeforeLastTurn: {
      int seen_turns = 0;
      size_t last_turn_idx = 0;
      for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].type == "turn/start") {
          ++seen_turns;
          last_turn_idx = i;
        }
      }
      if (seen_turns < 2 || last_turn_idx == 0) {
        return Error::make(ErrorDomain::Internal, "SINGLE_TURN_SESSION",
                           "Session has fewer than two turns");
      }
      cut_count = last_turn_idx;
      break;
    }
    case ForkCutMode::ExactSeq: {
      bool found = false;
      for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].seq == req.target_seq) {
          cut_count = i + 1;
          found = true;
          break;
        }
      }
      if (!found) {
        return Error::make(ErrorDomain::Internal, "FORK_TARGET_NOT_FOUND",
                           req.english ? "Target message no longer exists in session log"
                                       : "目标分支位点在会话日志中不存在");
      }
      break;
    }
    case ForkCutMode::LatestCompletedTurn: {
      auto completed = latestCompletedPrefixCount(events);
      if (!completed.has_value()) {
        return Error::make(ErrorDomain::Internal, "NO_COMPLETED_TURN",
                           req.english ? "No completed turn available to branch from"
                                       : "当前会话尚无已完成轮次可分支");
      }
      cut_count = *completed;
      break;
    }
    case ForkCutMode::HeadWithClosers: {
      cut_count = events.size();
      break;
    }
  }

  // 对齐原版：倒序扫描完整源日志继承当前最新非兜底 durable session/title，无则回退兜底标题、传入标题或首条提问
  std::wstring source_title;
  std::wstring fallback_source_title;
  for (size_t i = events.size(); i > 0; --i) {
    const auto& ev = events[i - 1];
    if (ev.type == "session/title" && ev.data.is_object() &&
        ev.data.contains("title") && ev.data["title"].is_string()) {
      const std::string& raw = ev.data["title"].get_ref<const std::string&>();
      if (raw.empty()) continue;
      const std::string sk = (ev.data.contains("source") && ev.data["source"].is_object())
                                 ? ev.data["source"].value("kind", std::string{})
                                 : std::string{};
      if (sk == "fallback") {
        if (fallback_source_title.empty()) fallback_source_title = utf::utf8ToWide(raw);
      } else {
        source_title = utf::utf8ToWide(raw);
        break;
      }
    }
  }
  if (source_title.empty()) source_title = std::move(fallback_source_title);
  if (source_title.empty()) {
    const std::wstring parent_id_w = utf::utf8ToWide(req.parent_id);
    if (!req.base_title.empty() && req.base_title != parent_id_w &&
        req.base_title != L"新会话" && req.base_title != L"Untitled Session") {
      source_title = req.base_title;
    } else {
      source_title = extractFirstUserPromptTitle(events);
    }
  }
  if (source_title.empty()) {
    source_title = req.english ? L"Untitled Session" : L"新会话";
  }

  // 严格以源日志 Header.cwd 为唯一权威工作区来源，杜绝未分组空 cwd 会话被误迁入其他目录
  std::optional<std::string> resolved_cwd;
  if (src_header.cwd.has_value() && !src_header.cwd->empty()) {
    resolved_cwd = src_header.cwd;
  }

  const size_t prefix_len = std::min<size_t>(static_cast<size_t>(cut_count), events.size());
  compat::SessionHeader h;
  h.id = "session-" + crypto::randomUuidV4();
  h.created_at_ms = nowEpochMs();
  h.cwd = resolved_cwd;
  h.is_seeded = true;
  // 按切点前缀折叠源会话头部与 agent-preset/selected，确保分支与侧边对话继承真实生效预设
  const auto prefix_span = std::span<const compat::SessionEvent>(events).first(prefix_len);
  const auto src_preset_state = compat::resolveSessionPresetState(src_header, prefix_span);
  h.agent_preset = !src_preset_state.recorded_preset.empty()
                       ? std::optional<std::string>(src_preset_state.recorded_preset)
                       : src_header.agent_preset;
  // 普通分支作为独立顶层会话不记录 parentSession；仅 side 子会话保留源会话关联
  if (req.origin_override == "side") {
    h.origin = req.origin_override;
    if (!req.parent_id.empty()) h.parent_session = req.parent_id;
  } else if (!req.origin_override.empty()) {
    h.origin = req.origin_override;
  }

  // 就地截断并重排 seq 追加 session/end-seed 与收口事件，避免深拷贝源事件流导致的 2 倍 JSON DOM 内存峰值
  events.resize(prefix_len);
  for (size_t i = 0; i < events.size(); ++i) {
    events[i].seq = static_cast<compat::SessionSeq>(i);
  }
  compat::SessionEvent seed_marker;
  seed_marker.type = "session/end-seed";
  seed_marker.seq = static_cast<compat::SessionSeq>(events.size());
  seed_marker.time_ms = h.created_at_ms;
  seed_marker.data = {{"inherited", true}};
  events.push_back(std::move(seed_marker));

  // 若源会话切点位于开放轮次内，统一在 session/end-seed 后以 forked 原因补齐 V4 收口事件
  auto closers = agent::computeInterruptedTurnClosers(
      events, static_cast<compat::SessionSeq>(events.size()), h.created_at_ms, "forked");
  for (auto& ce : closers) {
    events.push_back(std::move(ce));
  }

  // 统一委托 agent::computeForkResetEvents 清理所有分支继承的排队输入（sidechat 额外清理 Plan/Todo/Goal）
  auto resets = agent::computeForkResetEvents(
      events, static_cast<compat::SessionSeq>(events.size()), h.created_at_ms, req.origin_override == "side");
  for (auto& re : resets) {
    events.push_back(std::move(re));
  }

  // 先写入 Header 帧，再在内存中按帧预算压缩并单次刷盘，兼顾 O(页) 随机定位与高吞吐；中途失败清理孤儿目录
  auto created = session_store.createSession(h, {});
  if (!created) return created.error();
  const auto created_log_path = created.value().logPath();
  auto cleanupOrphanDir = [&]() {
    created = Error::make(ErrorDomain::Internal, "CLEANUP", "");
    std::error_code ec;
    if (!created_log_path.empty()) {
      std::filesystem::remove_all(compat::toNativeLongPath(created_log_path.parent_path()), ec);
    }
  };
  if (auto wr = created.value().appendEventsChunked(events); !wr) {
    auto err = wr.error();
    cleanupOrphanDir();
    return err;
  }

  const std::wstring fork_title =
      (req.origin_override == "side")
          ? (source_title + (req.english ? L" (side)" : L" (侧边)"))
          : formatNextForkTitle(source_title, req.taken_titles);
  compat::SessionEvent title_ev;
  title_ev.seq = created.value().nextSeq();
  title_ev.type = "session/title";
  title_ev.time_ms = h.created_at_ms;
  title_ev.data = {
      {"title", utf::wideToUtf8(fork_title)},
      {"messageSeqs", nlohmann::json::array()},
      {"source", {{"kind", "user"}}},
  };
  if (auto tr = created.value().appendEvents({title_ev}); !tr) {
    auto err = tr.error();
    cleanupOrphanDir();
    return err;
  }

  const std::string final_cwd = h.cwd.value_or("");
  ForkSessionResult out;
  out.row.id = h.id;
  out.row.title = fork_title;
  out.row.cwd = final_cwd;
  out.row.agent_preset = h.agent_preset.value_or("standard");
  out.row.parent_session_id = h.parent_session.value_or("");
  out.row.origin = req.origin_override;
  out.row.is_seeded = true;
  out.row.title_hydrated = true;
  out.row.workspace_label =
      final_cwd.empty() ? std::wstring(req.english ? L"Ungrouped" : L"未分组") : formatWorkspaceDisplayLabel(final_cwd);
  if (out.row.workspace_label.empty() && !final_cwd.empty()) out.row.workspace_label = utf::utf8ToWide(final_cwd);
  out.row.log_path = created_log_path;
  out.row.created_ms = h.created_at_ms;
  out.row.modified_ms = h.created_at_ms;
  // 仅同步重发最后一轮路径需要内存 seed_events（同步纳入 title_ev 保持与磁盘一致）；普通/侧边分支就地释放内存
  if (req.cut_mode == ForkCutMode::BeforeLastTurn) {
    events.push_back(std::move(title_ev));
    out.seed_events = std::move(events);
  }
  return out;
}

}  // namespace dsh::ui
