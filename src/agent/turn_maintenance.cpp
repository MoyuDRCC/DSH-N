#include "agent/turn_maintenance.h"

#include "agent/context_gov.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <random>
#include <thread>
#include <unordered_set>

namespace dsh::agent {

namespace {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

struct NormalizedSkillCatalogEntry {
  std::string name;
  std::string description;
};

// 折叠连续空白并按 Unicode 码点上限截断技能目录描述（超长追加 "..."）
std::string normalizeCatalogDescription(std::string_view raw, size_t max_chars = 500) {
  std::string collapsed;
  collapsed.reserve(raw.size());
  bool prev_space = true;
  for (unsigned char ch : raw) {
    if (std::isspace(ch)) {
      if (!prev_space) {
        collapsed.push_back(' ');
        prev_space = true;
      }
    } else {
      collapsed.push_back(static_cast<char>(ch));
      prev_space = false;
    }
  }
  while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
  if (utf::countCodePoints(collapsed) <= max_chars) return collapsed;
  return utf::capUtf8CodePoints(collapsed, max_chars - 3) + "...";
}

// 伪 XML 文本转义（仅用于渲染 <available_skills> 行，不存入 source.entries）
std::string escapeSkillCatalogText(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '&') out.append("&amp;");
    else if (c == '<') out.append("&lt;");
    else if (c == '>') out.append("&gt;");
    else out.push_back(c);
  }
  return out;
}

// 计算与原版 tool-skill/src/index.ts 字节级一致的目录指纹：sha256(entries.map(JSON.stringify([name, desc])).join("\n"))
std::string digestSkillCatalogEntries(const std::vector<NormalizedSkillCatalogEntry>& entries,
                                      bool incomplete = false) {
  crypto::Sha256 hasher;
  if (incomplete) hasher.update("incomplete\n");
  for (size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) hasher.update("\n");
    const nlohmann::json pair = nlohmann::json::array({entries[i].name, entries[i].description});
    hasher.update(pair.dump());
  }
  const auto digest = hasher.finalize();
  return crypto::toHexLower(digest);
}

// 容错解析外部/历史 skill-catalog 事件的 source.entries（格式非法时返回 nullopt 跳过）
std::optional<std::vector<NormalizedSkillCatalogEntry>> readSkillCatalogEntries(
    const nlohmann::json& source) {
  if (!source.is_object() || !source.contains("entries") || !source["entries"].is_array()) {
    return std::nullopt;
  }
  std::vector<NormalizedSkillCatalogEntry> out;
  out.reserve(source["entries"].size());
  for (const auto& item : source["entries"]) {
    if (!item.is_object()) return std::nullopt;
    auto nit = item.find("name");
    auto dit = item.find("description");
    if (nit == item.end() || !nit->is_string() || nit->get_ref<const std::string&>().empty() ||
        dit == item.end() || !dit->is_string()) {
      return std::nullopt;
    }
    out.push_back({nit->get<std::string>(), dit->get<std::string>()});
  }
  return out;
}

const nlohmann::json* extractUserMessageSource(const compat::SessionEvent& ev) noexcept {
  if (!ev.data.is_object()) return nullptr;
  if (auto it = ev.data.find("source"); it != ev.data.end() && it->is_object()) {
    return &(*it);
  }
  if (auto mit = ev.data.find("message"); mit != ev.data.end() && mit->is_object()) {
    if (auto sit = mit->find("source"); sit != mit->end() && sit->is_object()) {
      return &(*sit);
    }
  }
  return nullptr;
}

bool isToolEventError(const compat::SessionEvent& ev) noexcept {
  if (!ev.data.is_object()) return true;
  if (ev.data.contains("error")) return true;
  if (ev.type == "tool/ptc-dispatch") {
    return ev.data.value("isError", false);
  }
  if (auto mit = ev.data.find("message"); mit != ev.data.end() && mit->is_object()) {
    if (mit->value("isError", false) || mit->value("is_error", false)) return true;
  }
  return false;
}

}  // namespace

bool modelSupportsImages(const std::shared_ptr<llm::ProviderRegistry>& providers,
                         const llm::ModelSelection& sel) {
  if (providers) {
    if (auto mdef = providers->findModelDefinition(sel.provider, sel.model)) {
      if (!mdef->input_modalities.empty()) {
        return std::any_of(mdef->input_modalities.begin(), mdef->input_modalities.end(),
                           [](const std::string& m) { return m == "image"; });
      }
    }
  }
  std::string lower = sel.model;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  for (std::string_view tag : {"gpt-4o", "gpt-4.1", "gpt-5", "gpt-6", "o3", "o4", "claude-3",
                               "claude-sonnet-4", "claude-opus-4", "claude-haiku-4",
                               "claude-opus-5", "claude-sonnet-5",
                               "gemini", "deepseek-flash", "deepseek-v4.1", "glm-4v", "glm-5",
                               "kimi", "qwen-vl", "qwen2.5-vl", "qwen3-vl", "mimo", "minimax",
                               "vision", "-vl", "vl-", "pixtral"}) {
    if (lower.find(tag) != std::string::npos) return true;
  }
  return false;
}

std::string cancelCauseKindString(AgentCancelCause::Kind k) {
  switch (k) {
    case AgentCancelCause::Kind::User:     return "user";
    case AgentCancelCause::Kind::Parent:   return "parent";
    case AgentCancelCause::Kind::Hook:     return "hook";
    case AgentCancelCause::Kind::Disposed: return "disposed";
  }
  return "user";
}

bool isContextOverflowError(const Error& err) {
  if (err.code == "CONTEXT_LENGTH_EXCEEDED" || err.code == "CONTEXT_WINDOW_EXCEEDED") return true;
  const std::string m = toLowerAscii(err.message);
  return m.find("context_length_exceeded") != std::string::npos ||
         m.find("maximum context length") != std::string::npos ||
         m.find("prompt is too long") != std::string::npos ||
         m.find("token count exceeds") != std::string::npos;
}

bool isImageOffloadError(const Error& err) {
  if (err.code == "IMAGE_OFFLOAD_REQUIRED") return true;
  const std::string m = toLowerAscii(err.message);
  return m.find("does not support image") != std::string::npos ||
         m.find("unsupported image") != std::string::npos ||
         m.find("too many images") != std::string::npos;
}

size_t requestedImageOffloadCount(const Error& err) {
  const std::string m = toLowerAscii(err.message);
  // 若错误表示模型完全不支持图片，则一次性卸载全部可见图片；否则按错误计数或单次批量卸载
  if (m.find("does not support image") != std::string::npos ||
      m.find("unsupported image") != std::string::npos ||
      m.find("vision not supported") != std::string::npos) {
    return 64;
  }
  // 尝试从错误文案提取 "offload N" / "remove N" 等数量，未指明则批量卸载 4 张以减少反复撞错
  for (const char* kw : {"offload ", "offloadimages\":", "remove "}) {
    const size_t pos = m.find(kw);
    if (pos == std::string::npos) continue;
    size_t p = pos + std::char_traits<char>::length(kw);
    while (p < m.size() && (m[p] == ' ' || m[p] == ':')) ++p;
    size_t val = 0;
    bool has_digit = false;
    while (p < m.size() && std::isdigit(static_cast<unsigned char>(m[p]))) {
      has_digit = true;
      val = val * 10 + static_cast<size_t>(m[p] - '0');
      ++p;
    }
    if (has_digit && val > 0) return std::min<size_t>(val, 64);
  }
  return (m.find("too many images") != std::string::npos) ? 4 : 1;
}

std::vector<std::pair<compat::SessionSeq, size_t>> findOffloadableImages(
    const std::vector<compat::SessionEvent>& snap,
    size_t max_count) {
  std::vector<std::pair<compat::SessionSeq, size_t>> victims;
  if (max_count == 0) return victims;
  for (const auto& n : buildSurfaceNodes(snap)) {
    // 严格对齐原版 compaction-image-offload：仅允许卸载 user/message 与 tool/result 中的图像块
    if (n.event_type != "user/message" && n.event_type != "tool/result") continue;
    size_t img_ord = 0;
    for (const auto& b : n.message.content) {
      if (b.type == llm::ContentBlock::Type::Image) {
        if (!b.image_offloaded) {
          victims.emplace_back(n.seq, img_ord);
          if (victims.size() >= max_count) return victims;
        }
        ++img_ord;
      }
    }
  }
  return victims;
}

std::optional<compat::SessionEvent> buildBatchImageOffloadEvent(
    const std::vector<compat::SessionEvent>& snap,
    const Error& err,
    int64_t now_ms) {
  const auto victims = findOffloadableImages(snap, requestedImageOffloadCount(err));
  if (victims.empty()) return std::nullopt;
  // 按 seq 归并批量图片卸载目标，单次事件卸载多张最早图片，避免反复撞错
  std::map<compat::SessionSeq, std::vector<size_t>> by_seq;
  for (const auto& [vseq, vidx] : victims) by_seq[vseq].push_back(vidx);
  nlohmann::json targets = nlohmann::json::array();
  for (const auto& [vseq, idxs] : by_seq) {
    targets.push_back({{"seq", vseq}, {"imageIndexes", idxs}});
  }
  return compat::SessionEvent{"image/offload", 0, now_ms, {{"targets", std::move(targets)}}};
}

ScopedToolFilter mergeToolFilters(const ScopedToolFilter& preset_filter,
                                  const ScopedToolFilter& session_filter) {
  ScopedToolFilter merged = preset_filter;
  if (merged.allow_only.empty()) {
    merged.allow_only = session_filter.allow_only;
  } else if (!session_filter.allow_only.empty()) {
    std::erase_if(merged.allow_only, [&](const std::string& n) {
      return !session_filter.allow_only.contains(n);
    });
    if (merged.allow_only.empty()) merged.allow_only.insert("__none__");
  }
  for (const auto& d : session_filter.deny) merged.deny.insert(d);
  return merged;
}

int64_t computeScaledRetainTokens(int64_t ctx_win,
                                  int max_out_tokens,
                                  int64_t compact_trigger,
                                  int64_t base_retain_tokens) noexcept {
  const int64_t eff_out = max_out_tokens > 0 ? max_out_tokens : 8192;
  const int64_t msg_budget = std::max<int64_t>(4096, ctx_win - eff_out);
  return std::min<int64_t>(compact_trigger / 2,
                           std::max<int64_t>(base_retain_tokens, (msg_budget * 16) / 100));
}

nlohmann::json buildTurnEndReasonJson(std::string_view end_kind,
                                      const AgentCancelCause& cancel_cause,
                                      const std::optional<Error>& end_error) {
  if (end_kind == "aborted") {
    nlohmann::json obj = {{"kind", "aborted"}, {"reason", {{"kind", cancelCauseKindString(cancel_cause.kind)}}}};
    if (cancel_cause.kind == AgentCancelCause::Kind::Hook && !cancel_cause.reason.empty()) {
      obj["reason"]["reason"] = cancel_cause.reason;
    }
    return obj;
  }
  if (end_kind == "error" && end_error.has_value()) {
    return {{"kind", "error"}, {"error", {{"code", end_error->code}, {"message", end_error->message}}}};
  }
  return {{"kind", std::string(end_kind)}};
}

compat::SessionEvent buildAbortedAssistantEvent(const llm::AssistantStreamAccumulator& acc,
                                                const llm::ModelSelection& sel,
                                                int turn,
                                                int step,
                                                int64_t now_ms) {
  const auto assembled = acc.assembledBlocks();
  const bool has_visible_text = std::any_of(assembled.begin(), assembled.end(), [](const llm::ContentBlock& b) {
    return b.type == llm::ContentBlock::Type::Text && !b.text.empty();
  });
  if (!has_visible_text) {
    return {"assistant/attempt", 0, now_ms, {{"turn", turn}, {"step", step}, {"stream", acc.compactRecordsJson()}}};
  }
  llm::Message partial;
  partial.role = llm::Message::Role::Assistant;
  partial.source = {{"kind", "model"}, {"provider", sel.provider}, {"model", sel.model}};
  for (const auto& b : assembled) {
    if (b.type == llm::ContentBlock::Type::Text || b.type == llm::ContentBlock::Type::Reasoning) {
      partial.content.push_back(b);
    }
  }
  compat::SessionEvent am{"assistant/message", 0, now_ms,
                          {{"turn", turn},
                           {"step", step},
                           {"message", llm::messageToJson(partial)},
                           {"stream", acc.compactRecordsJson()},
                           {"interrupted", true}}};
  am.surface_op = true;
  if (acc.usage().has_value()) am.data["usage"] = llm::usageToJson(*acc.usage());
  return am;
}

compat::SessionEvent buildLlmRetryEvent(int turn,
                                        int step,
                                        std::string_view retry_id,
                                        std::string_view provider,
                                        std::string_view mode,
                                        std::string_view policy_key,
                                        int retry,
                                        std::optional<int> max_retries,
                                        int64_t delay_ms,
                                        const Error& err,
                                        int64_t now_ms) {
  nlohmann::json data = {
      {"retryId", std::string(retry_id)},
      {"turn", turn},
      {"step", step},
      {"provider", std::string(provider)},
      {"mode", std::string(mode)},
      {"policyKey", std::string(policy_key)},
      {"retry", retry},
      {"delayMs", delay_ms},
      {"failure", {{"code", err.code}, {"message", err.message}}},
  };
  if (mode != "always" && max_retries.has_value() && *max_retries >= 0) {
    data["maxRetries"] = *max_retries;
  }
  return {"llm/retry", 0, now_ms, std::move(data)};
}

compat::SessionEvent buildLlmRetryStartedEvent(int turn,
                                               int step,
                                               std::string_view retry_id,
                                               int retry,
                                               int64_t now_ms) {
  return {"llm/retry-started",
          0,
          now_ms,
          {{"retryId", std::string(retry_id)},
           {"turn", turn},
           {"step", step},
           {"retry", retry}}};
}

compat::SessionEvent buildMessageFeedbackEvent(const std::vector<compat::SessionEvent>& existing_events,
                                               std::string_view session_id,
                                               std::string message_id,
                                               int rating,
                                               const std::vector<std::string>& categories,
                                               std::string_view note,
                                               int64_t now_ms) {
  const std::string sid(session_id);
  if (rating == 0) {
    return {"feedback/message-delete", 0, now_ms, {{"sessionId", sid}, {"messageId", std::move(message_id)}}};
  }
  auto trimCopy = [](std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
  };
  auto isAllowedCat = [](std::string_view c) {
    return c == "task-result" || c == "instruction-following" || c == "product-interaction" ||
           c == "service-stability" || c == "resource-cost" || c == "security-privacy-permission" ||
           c == "other";
  };
  int64_t created_at = now_ms;
  int64_t prev_updated_at = 0;
  for (const auto& ev : existing_events) {
    if (ev.type == "feedback/message-put" && ev.data.is_object() &&
        ev.data.value("sessionId", sid) == sid &&
        ev.data.contains("item") && ev.data["item"].is_object() &&
        ev.data["item"].value("messageId", std::string{}) == message_id) {
      created_at = ev.data["item"].value("createdAt", created_at);
      prev_updated_at = std::max(prev_updated_at, ev.data["item"].value("updatedAt", int64_t{0}));
    } else if (ev.type == "feedback/message-delete" && ev.data.is_object() &&
               ev.data.value("sessionId", sid) == sid &&
               ev.data.value("messageId", std::string{}) == message_id) {
      created_at = now_ms;
      prev_updated_at = 0;
    }
  }
  const int64_t updated_at = std::max({now_ms, created_at, prev_updated_at});
  nlohmann::json item = {
      {"messageId", std::move(message_id)},
      {"rating", rating > 0 ? "positive" : "negative"},
      {"version", crypto::randomUuidV4()},
      {"createdAt", created_at},
      {"updatedAt", updated_at},
  };
  if (!categories.empty() && isAllowedCat(categories.front())) {
    item["category"] = categories.front();
  }
  // 校验非空白后原样保留 note 文本（对齐原版 message-feedback note.trim().length > 0）
  if (!trimCopy(note).empty()) item["note"] = utf::capUtf8Prefix(note, 8192);
  return {"feedback/message-put", 0, now_ms, {{"sessionId", sid}, {"item", std::move(item)}}};
}

void sleepInterruptibly(int64_t total_ms, std::stop_token stop) {
  int64_t rem = std::max<int64_t>(0, total_ms);
  while (rem > 0 && !stop.stop_requested()) {
    const int64_t slice = std::min<int64_t>(rem, 25);
    std::this_thread::sleep_for(std::chrono::milliseconds(slice));
    rem -= slice;
  }
}

int64_t applyRetryJitter(int64_t delay_ms, double jitter_ratio) {
  if (jitter_ratio <= 0.0 || delay_ms <= 0) return delay_ms;
  thread_local std::mt19937_64 rng{std::random_device{}()};
  std::uniform_real_distribution<double> dist(1.0 - jitter_ratio, 1.0 + jitter_ratio);
  return std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(delay_ms) * dist(rng))));
}

void hydrateMessageAttachments(std::vector<llm::Message>& messages,
                               const compat::AttachmentStore& attachments) {
  for (auto& m : messages) {
    for (auto& b : m.content) {
      if (b.type == llm::ContentBlock::Type::Image && !b.image_offloaded &&
          b.text.empty() && !b.image_hash.empty()) {
        if (auto bytes = attachments.getBytes(b.image_hash)) {
          b.text = crypto::toBase64(bytes.value());
        }
      }
    }
  }
}

bool hasRunningBackgroundSubagent(const std::vector<compat::SessionEvent>& events, compat::SessionSeq from_seq) {
  // 仅追踪 seq >= from_seq 的实际后台启动子代理（tool/result 或 tool/ptc-dispatch 中 meta.background == true，或显式后台 subagent/spawn），
  // 避免 PTC/workflow 内部同步前台子代理因 subagent/catalog 长期滞留阻塞 Goal 自动续跑
  std::unordered_set<std::string> running;
  for (const auto& ev : events) {
    if (ev.seq < from_seq) continue;
    if (!ev.data.is_object()) continue;
    if ((ev.type == "tool/result" || ev.type == "tool/ptc-dispatch") &&
        ev.data.contains("meta") && ev.data["meta"].is_object()) {
      const auto& meta = ev.data["meta"];
      if (meta.contains("background") && meta["background"].is_boolean() && meta["background"].get<bool>() &&
          meta.contains("childSessionId") && meta["childSessionId"].is_string()) {
        const std::string cid = meta["childSessionId"].get<std::string>();
        if (!cid.empty()) running.insert(cid);
      }
    } else if (ev.type == "subagent/spawn") {
      const bool is_bg = !ev.data.contains("background") ||
                         (ev.data["background"].is_boolean() && ev.data["background"].get<bool>());
      if (is_bg) {
        const std::string cid = (ev.data.contains("childSessionId") && ev.data["childSessionId"].is_string())
                                    ? ev.data["childSessionId"].get<std::string>()
                                    : std::string{};
        if (!cid.empty()) running.insert(cid);
      }
    } else if (ev.type == "subagent/end") {
      if (ev.data.contains("childSessionId") && ev.data["childSessionId"].is_string()) {
        const std::string cid = ev.data["childSessionId"].get<std::string>();
        if (!cid.empty()) running.erase(cid);
      }
    } else if (ev.type == "user/message" && ev.data.contains("source") && ev.data["source"].is_object()) {
      const auto& src = ev.data["source"];
      const std::string sk = (src.contains("kind") && src["kind"].is_string()) ? src["kind"].get<std::string>() : std::string{};
      if (sk == "subagent-settled" || sk == "subagent-notification") {
        if (src.contains("senderSessionId") && src["senderSessionId"].is_string()) {
          const std::string cid = src["senderSessionId"].get<std::string>();
          if (!cid.empty()) running.erase(cid);
        }
      }
    }
  }
  return !running.empty();
}

std::unordered_set<std::string> collectLoadedSkillsFromEvents(
    const std::vector<compat::SessionEvent>& events,
    bool is_ptc_mode) {
  std::unordered_set<std::string> loaded;
  for (const auto& ev : events) {
    if (!ev.data.is_object()) continue;
    if (ev.type == "user/message") {
      const nlohmann::json* src = nullptr;
      if (ev.data.contains("source") && ev.data["source"].is_object()) {
        src = &ev.data["source"];
      } else if (ev.data.contains("message") && ev.data["message"].is_object() &&
                 ev.data["message"].contains("source") && ev.data["message"]["source"].is_object()) {
        src = &ev.data["message"]["source"];
      }
      if (src) {
        const std::string kind = src->value("kind", "");
        if (kind == "skill" || kind == "skill-invocation") {
          const std::string name = src->value("name", "");
          if (!name.empty()) loaded.insert(name);
        }
      }
    } else if (!is_ptc_mode && ev.type == "session/request") {
      if (ev.data.contains("tools") && ev.data["tools"].is_array()) {
        for (const auto& t : ev.data["tools"]) {
          if (t.is_object()) {
            const std::string tname = t.value("name", "");
            if (tname == "document_render" || tname == "document_convert" || tname == "document_recalculate" ||
                tname == "office_render" || tname == "office_convert" || tname == "office_recalculate") {
              loaded.insert("office");
              break;
            }
          }
        }
      }
    }
  }
  return loaded;
}

std::unordered_set<std::string> collectLoadedMcpToolsFromEvents(
    const std::vector<compat::SessionEvent>& events) {
  std::unordered_set<std::string> loaded;
  // 扫描全量历史日志（不限于活跃 surface），确保 Compaction 后按需加载的 MCP 工具持续可重放
  for (const auto& ev : events) {
    if (ev.type != "tool/result" && ev.type != "tool/ptc-dispatch") continue;
    const auto mit = ev.data.find("meta");
    if (mit == ev.data.end() || !mit->is_object()) continue;
    // PTC 外层 tool/result 的 meta.loadedTools 仅汇总执行成功的内层 load_tools，不受外层报错影响
    const auto cit = mit->find("cardType");
    const bool is_ptc_result =
        (ev.type == "tool/result" && cit != mit->end() && cit->is_string() &&
         cit->get_ref<const std::string&>() == "ptc");
    if (!is_ptc_result && isToolEventError(ev)) continue;
    const auto lit = mit->find("loadedTools");
    if (lit == mit->end() || !lit->is_array()) continue;
    for (const auto& item : *lit) {
      if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
        loaded.insert(item.get<std::string>());
      }
    }
  }
  return loaded;
}

std::vector<compat::SkillDescriptor> collectStepActiveSkills(
    const SessionBootstrapContext& boot,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const DynamicSkillRegistry* dynamic_skills,
    const SkillQueryContext& query_ctx) {
  if (!boot.enable_default_skills) return {};
  std::vector<compat::SkillDescriptor> all_skills;
  std::unordered_set<std::string> seen_names;

  // 1) 磁盘技能（远端执行宿主过滤本机文件系统技能）
  if (!query_ctx.is_remote_host) {
    for (auto& d : compat::discoverSkills(dsh_home, ws_opt)) {
      if (d.name.empty()) continue;
      if (!seen_names.insert(d.name).second) continue;
      if (d.disable_model_invocation) continue;
      all_skills.push_back(std::move(d));
    }
  }

  // 2) 上下文感知动态技能注册表（已内置远端宿主与提供方作用域门控）
  if (dynamic_skills != nullptr) {
    for (auto& entry : dynamic_skills->collectAll(query_ctx)) {
      if (entry.name.empty()) continue;
      if (!seen_names.insert(entry.name).second) continue;
      if (!entry.model_invocable) continue;
      all_skills.push_back({std::move(entry.name), std::move(entry.description), std::move(entry.resource_dir), false});
    }
  }

  // 3) 内置默认技能（不覆盖高优先级同名技能）
  auto ensureBuiltinSkill = [&](std::string name, std::string desc) {
    if (seen_names.insert(name).second) {
      all_skills.push_back({std::move(name), std::move(desc), {}, false});
    }
  };
  ensureBuiltinSkill(
      "dsh-doc",
      "Official guide for authoring custom Agent Presets, Plugin Bundles, and Skills in DSH-N.");
  ensureBuiltinSkill(
      "office",
      "Inspect, render, convert, and recalculate Word (.docx/.doc/.odt), Excel (.xlsx/.xls/.ods), PowerPoint (.pptx/.ppt/.odp), and PDF documents.");

  // 4) 插件启动钩子附加技能（子智能体过滤主会话独占推荐技能）
  for (const auto& sk : boot.extra_skills) {
    if (sk.name.empty()) continue;
    if (query_ctx.delegation_depth > 0 &&
        (sk.name == "official-plugins" || sk.name == "personalized-pages")) {
      continue;
    }
    if (!seen_names.insert(sk.name).second) continue;
    if (sk.disable_model_invocation) continue;
    all_skills.push_back(sk);
  }

  if (!preset.excluded_skills.empty()) {
    std::erase_if(all_skills, [&](const compat::SkillDescriptor& d) {
      return preset.excluded_skills.contains(d.name);
    });
  }
  std::sort(all_skills.begin(), all_skills.end(),
            [](const compat::SkillDescriptor& a, const compat::SkillDescriptor& b) { return a.name < b.name; });
  return all_skills;
}

std::optional<compat::SessionEvent> reconcileSkillCatalogEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    const std::vector<compat::SkillDescriptor>& all_skills,
    int64_t now_ms) {
  std::vector<NormalizedSkillCatalogEntry> entries;
  entries.reserve(all_skills.size());
  for (const auto& sk : all_skills) {
    if (sk.name.empty()) continue;
    entries.push_back({sk.name, normalizeCatalogDescription(sk.description, 500)});
  }
  const std::string desired_digest = digestSkillCatalogEntries(entries, false);

  // 扫描全量 events 判断历史是否已发布过合法 skill-catalog，并从活跃 Surface 取最后一条合法目录的指纹
  const auto active_nodes = buildSurfaceNodes(existing_events);
  std::unordered_set<compat::SessionSeq> visible_seqs;
  visible_seqs.reserve(active_nodes.size());
  for (const auto& n : active_nodes) visible_seqs.insert(n.seq);

  bool published = false;
  std::optional<std::string> visible_digest;
  for (size_t i = existing_events.size(); i > 0; --i) {
    const auto& ev = existing_events[i - 1];
    if (ev.type != "user/message") continue;
    const nlohmann::json* src = extractUserMessageSource(ev);
    if (src == nullptr || src->value("kind", std::string{}) != "skill-catalog") continue;
    auto parsed = readSkillCatalogEntries(*src);
    if (!parsed.has_value()) continue;
    published = true;
    if (visible_seqs.contains(ev.seq)) {
      const bool incomplete =
          src->contains("incomplete") && (*src)["incomplete"].is_boolean() && (*src)["incomplete"].get<bool>();
      visible_digest = digestSkillCatalogEntries(*parsed, incomplete);
      break;
    }
  }

  if (visible_digest.has_value() && *visible_digest == desired_digest) {
    return std::nullopt;
  }
  // 仅从未发布且当前无技能时跳过；曾发布后清空技能时必须发射空列表替换更新
  if (!published && entries.empty()) {
    return std::nullopt;
  }

  nlohmann::json entries_json = nlohmann::json::array();
  std::string list_block;
  for (const auto& entry : entries) {
    entries_json.push_back({{"name", entry.name}, {"description", entry.description}});
    list_block += "- `" + entry.name + "`: " + escapeSkillCatalogText(entry.description) + "\n";
  }

  std::string body = "<system-reminder>\n";
  if (!published) {
    body += "A skill is a reusable set of task-specific instructions. "
            "The following skills are available in this session:\n\n"
            "<available_skills>\n" +
            list_block +
            "</available_skills>\n\n"
            "If the user names a skill, or the task clearly matches a skill's description, "
            "call the `skill` tool with the exact skill name before taking task actions. "
            "Load all applicable skills, then follow their full instructions. "
            "This catalog contains summaries only; do not infer or follow a skill's instructions "
            "until it has been loaded.\n"
            "A user may also invoke a skill directly; its <skill_content> block then appears "
            "in this conversation. Follow it, and do not call the `skill` tool again for that skill.\n"
            "</system-reminder>";
  } else {
    body += "The available skill catalog changed. This complete catalog replaces every earlier "
            "available-skills list in this session:\n\n"
            "<available_skills>\n" +
            list_block +
            "</available_skills>\n\n";
    if (entries.empty()) {
      body += "No skills are currently available through the `skill` tool. "
              "Do not use names from earlier skill catalogs.\n"
              "A user may still invoke a skill directly; its <skill_content> block then appears "
              "in this conversation. Follow it, and do not call the `skill` tool for it.\n"
              "</system-reminder>";
    } else {
      body += "Use only names in this replacement catalog. If the user names a listed skill, "
              "or the task clearly matches its description, call the `skill` tool with the exact "
              "name before acting.\n"
              "A user may also invoke a skill directly; its <skill_content> block then appears "
              "in this conversation. Follow it, and do not call the `skill` tool again for that skill.\n"
              "</system-reminder>";
    }
  }

  llm::Message m;
  m.role = llm::Message::Role::User;
  m.source = {
      {"kind", "skill-catalog"},
      {"form", "catalog"},
      {"entries", std::move(entries_json)},
  };
  if (published) m.source["update"] = true;
  m.content.push_back({llm::ContentBlock::Type::Text, std::move(body)});

  compat::SessionEvent ev{"user/message", 0, now_ms, llm::messageToJson(m)};
  ev.surface_op = true;
  return ev;
}

std::vector<compat::SessionEvent> buildStepReconcileBatch(
    const std::vector<compat::SessionEvent>& snap,
    const SystemPromptAssemblyInput& sp_in,
    const SessionBootstrapContext& boot,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const std::vector<compat::SkillDescriptor>& all_skills,
    bool& boot_extra_emitted,
    int turn,
    int step,
    int64_t ts_ms) {
  std::vector<compat::SessionEvent> evs;
  if (auto sys_ev = reconcileSystemPromptEvent(snap, collectActivePromptSections(sp_in), turn, step, ts_ms)) {
    evs.push_back(std::move(*sys_ev));
  }
  // 对齐原版首轮 4 条上下文注入精确顺序：agent-instructions → runtime-context → skill-catalog → time-context
  auto boot_evs = reconcileBootstrapContextEvents(
      snap, boot, preset, dsh_home, ws_opt, all_skills, boot_extra_emitted, ts_ms);
  bool inserted_rt = false;
  auto rt_ev = reconcileRuntimeContextEvent(snap, sp_in, ts_ms);
  for (auto& be : boot_evs) {
    const std::string bkind =
        (be.data.is_object() && be.data.contains("source") && be.data["source"].is_object())
            ? be.data["source"].value("kind", std::string{})
            : std::string{};
    if (!inserted_rt && rt_ev.has_value() && bkind == "skill-catalog") {
      evs.push_back(std::move(*rt_ev));
      inserted_rt = true;
    }
    evs.push_back(std::move(be));
  }
  if (!inserted_rt && rt_ev.has_value()) {
    evs.push_back(std::move(*rt_ev));
  }
  if (preset.id != "minimal") {
    if (auto tm_ev = reconcileTimeContextEvent(snap, ts_ms)) {
      evs.push_back(std::move(*tm_ev));
    }
  }
  return evs;
}

Result<std::vector<compat::SessionEvent>> generateCompactionBatch(
    const std::vector<compat::SessionEvent>& snap,
    const std::shared_ptr<llm::ProviderRegistry>& providers,
    const llm::ModelSelection& sel,
    const std::vector<llm::ToolSchema>& tool_schemas,
    const compat::AttachmentStore* attachments,
    int64_t retain_recent_tokens,
    int summary_max_tokens,
    size_t fallback_keep_turns,
    std::optional<int> turn,
    std::string_view manual_summary,
    std::stop_token stop,
    std::string_view session_id) {
  const int64_t ts_ms = nowEpochMs();
  if (!manual_summary.empty()) {
    return buildCompactionEvents(snap, manual_summary, 0, ts_ms, fallback_keep_turns, turn);
  }
  auto span = findBalancedCompactionSpan(snap, retain_recent_tokens);
  if (!span.has_value()) {
    return std::vector<compat::SessionEvent>{};
  }
  // 严格透传 LLM 摘要错误，绝不用残缺大纲 stub 覆盖真实上下文
  return runStreamingLlmCompaction(
      snap, *span, providers, sel, tool_schemas, attachments,
      0, ts_ms, turn, std::nullopt, summary_max_tokens, stop, session_id);
}

}  // namespace dsh::agent
