#include "proto/rpc/sdk_server.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"

#include <algorithm>
#include <chrono>

namespace dsh::proto::rpc {

namespace {

std::optional<agent::SandboxMode> parsePermissionModePreset(std::string_view mode) noexcept {
  if (mode == "read-only" || mode == "readonly") return agent::SandboxMode::ReadOnly;
  if (mode == "workspace-write" || mode == "default") return agent::SandboxMode::WorkspaceWrite;
  if (mode == "danger-full-access" || mode == "bypassPermissions" || mode == "full-access") {
    return agent::SandboxMode::DangerFullAccess;
  }
  return std::nullopt;
}

std::string canonicalizeHostDir(const std::filesystem::path& p) {
  std::error_code ec;
  auto abs = std::filesystem::absolute(p, ec);
  if (ec) abs = p;
  auto weak = std::filesystem::weakly_canonical(abs, ec);
  return utf::wideToUtf8((ec ? abs : weak).wstring());
}

nlohmann::json serializeQuestionItem(const agent::UserQuestionItem& item, size_t idx) {
  nlohmann::json opts = nlohmann::json::array();
  for (const auto& opt : item.options) {
    nlohmann::json o = {{"label", opt.label}};
    if (!opt.description.empty()) o["description"] = opt.description;
    opts.push_back(std::move(o));
  }
  nlohmann::json q = {
      {"id", "q_" + std::to_string(idx + 1)},
      {"question", item.question},
      {"options", std::move(opts)},
      {"multiSelect", item.multi_select},
  };
  if (!item.header.empty()) q["header"] = item.header;
  return q;
}

}  // namespace

// 反向桥接 ask_user_question 至 SDK 宿主的 user-question/ask 请求与取消通知
class HarnessSdkServer::SdkQuestionGate final : public agent::IUserInteractionGate {
public:
  SdkQuestionGate(HarnessSdkServer& owner, JsonRpcPeer& peer)
      : owner_(owner), peer_(peer) {}

  agent::UserQuestionResponse askQuestions(
      std::string_view session_id,
      std::string_view /*call_id*/,
      const std::vector<agent::UserQuestionItem>& questions,
      std::stop_token stop) override {
    agent::UserQuestionResponse resp;
    bool enabled = false;
    {
      std::scoped_lock lk(owner_.state_mu_);
      enabled = owner_.user_questions_enabled_ && !owner_.shutting_down_;
    }
    if (!enabled || !owner_.ownsOrDescendsFromOwned(session_id) || stop.stop_requested()) {
      resp.cancelled = true;
      return resp;
    }

    const std::string request_id = "uq_" + crypto::randomUuidV4();
    nlohmann::json q_arr = nlohmann::json::array();
    std::unordered_map<std::string, size_t> qid_to_idx;
    for (size_t i = 0; i < questions.size(); ++i) {
      qid_to_idx["q_" + std::to_string(i + 1)] = i;
      q_arr.push_back(serializeQuestionItem(questions[i], i));
    }

    nlohmann::json req_params = {
        {"requestId", request_id},
        {"sessionId", std::string(session_id)},
        {"questions", std::move(q_arr)},
    };

    auto rpc_res = peer_.callClient("user-question/ask", std::move(req_params), stop);
    if (!rpc_res) {
      if (stop.stop_requested() || rpc_res.error().domain == ErrorDomain::Cancelled) {
        (void)peer_.notifyClient("user-question.cancelled", {
            {"requestId", request_id},
            {"sessionId", std::string(session_id)},
        });
      }
      resp.cancelled = true;
      return resp;
    }

    const auto& val = rpc_res.value();
    if (val.is_object() && val.contains("cancelled") && val["cancelled"].is_boolean() &&
        val["cancelled"].get<bool>()) {
      resp.cancelled = true;
      return resp;
    }

    resp.answers.resize(questions.size());
    std::vector<bool> answered(questions.size(), false);
    auto parseAnswerEntry = [&](const nlohmann::json& entry, size_t fallback_idx) {
      size_t idx = fallback_idx;
      if (entry.is_object()) {
        if (entry.contains("id")) {
          if (!entry["id"].is_string()) return;
          auto it = qid_to_idx.find(entry["id"].get<std::string>());
          if (it == qid_to_idx.end()) return;
          idx = it->second;
        }
        if (idx >= resp.answers.size() || answered[idx]) return;
        answered[idx] = true;
        if (entry.contains("selected") && entry["selected"].is_array()) {
          for (const auto& s : entry["selected"]) {
            if (s.is_string()) resp.answers[idx].push_back(s.get<std::string>());
          }
        }
        if (entry.contains("custom") && entry["custom"].is_string()) {
          const std::string custom = entry["custom"].get<std::string>();
          if (!custom.empty()) resp.answers[idx].push_back(custom);
        }
        return;
      }
      if (idx >= resp.answers.size() || answered[idx]) return;
      answered[idx] = true;
      if (entry.is_array()) {
        for (const auto& s : entry) {
          if (s.is_string()) resp.answers[idx].push_back(s.get<std::string>());
        }
      } else if (entry.is_string()) {
        resp.answers[idx].push_back(entry.get<std::string>());
      }
    };
    if (val.is_object() && val.contains("answers") && val["answers"].is_array()) {
      const auto& ans_arr = val["answers"];
      for (size_t i = 0; i < ans_arr.size(); ++i) {
        parseAnswerEntry(ans_arr[i], i);
      }
    } else if (val.is_array()) {
      for (size_t i = 0; i < val.size(); ++i) {
        parseAnswerEntry(val[i], i);
      }
    }
    return resp;
  }

private:
  HarnessSdkServer& owner_;
  JsonRpcPeer& peer_;
};

HarnessSdkServer::HarnessSdkServer(SdkServerDeps deps, JsonRpcPeer& peer)
    : deps_(std::move(deps)),
      peer_(peer),
      question_gate_(std::make_unique<SdkQuestionGate>(*this, peer)),
      cwd_(canonicalizeHostDir(std::filesystem::current_path())),
      provider_(deps_.default_provider),
      model_(deps_.default_model),
      reasoning_effort_(deps_.default_reasoning_effort) {
  if (deps_.session_mgr) {
    deps_.session_mgr->setInteractionGate(question_gate_.get());
  }

  if (deps_.bus) {
    auto guard = bus_guard_;
    // 1. 实时推送所有已落盘会话事件（session.event）与子代理结束事件（subagent.finished）
    bus_subs_.push_back(deps_.bus->subscribe<agent::SessionEventNotice>(
        [this, guard](const agent::SessionEventNotice& notice) {
          std::scoped_lock blk(guard->mu);
          if (!guard->alive) return;
          const std::string& sid = notice.session.session_id;
          {
            std::scoped_lock lk(state_mu_);
            if (shutting_down_) return;
            if (notice.event.type == "turn/end") {
              if (auto it = sessions_.find(sid); it != sessions_.end()) {
                const auto& reason = notice.event.data.value("reason", nlohmann::json::object());
                const std::string kind = reason.is_object() ? reason.value("kind", "") : "";
                if (kind == "error") {
                  std::string msg = "Turn ended with error";
                  if (reason.contains("error") && reason["error"].is_object()) {
                    msg = reason["error"].value("message", msg);
                  }
                  it->second->unrecovered_error = std::move(msg);
                  it->second->error_at_seq = notice.event.seq;
                } else if (it->second->unrecovered_error.has_value() &&
                           notice.event.seq >= it->second->error_at_seq) {
                  it->second->unrecovered_error.reset();
                }
              }
            }
          }

          nlohmann::json ev_payload = {
              {"sessionId", sid},
              {"event", compat::SessionStore::serializeEvent(notice.event)},
          };
          (void)peer_.notifyClient("session.event", ev_payload);

          if (notice.event.type == "subagent/end" && notice.event.data.is_object()) {
            const auto& d = notice.event.data;
            const std::string child_id = d.value("childSessionId", d.value("id", ""));
            const std::string stop_reason = d.value("stopReason", "completed");
            const bool is_err = d.value("isError", false);
            const bool ok = !is_err && ((stop_reason == "completed") ||
                                        (stop_reason == "max-tokens" && deps_.max_tokens_as_success));
            nlohmann::json sub_fin = {
                {"provider", d.value("provider", "local")},
                {"agentId", child_id},
                {"parentSessionId", sid},
                {"childSessionId", child_id},
                {"status", ok ? "ok" : "error"},
                {"stopReason", stop_reason},
            };
            if (d.contains("lastAssistantMessage") && d["lastAssistantMessage"].is_array()) {
              sub_fin["lastAssistantMessage"] = d["lastAssistantMessage"];
            }
            (void)peer_.notifyClient("subagent.finished", sub_fin);
            wait_cv_.notify_all();
          } else if (notice.event.type == "user/message" && notice.event.data.is_object() &&
                     notice.event.data.contains("source") && notice.event.data["source"].is_object() &&
                     notice.event.data["source"].value("kind", std::string{}) == "subagent-settled") {
            const auto& src = notice.event.data["source"];
            const std::string child_id = src.value("senderSessionId", std::string{});
            const std::string stop_reason = src.value("stopReason", std::string{"completed"});
            const bool ok = (stop_reason == "completed") ||
                            (stop_reason == "max-tokens" && deps_.max_tokens_as_success);
            nlohmann::json sub_fin = {
                {"provider", "local"},
                {"agentId", child_id},
                {"parentSessionId", sid},
                {"childSessionId", child_id},
                {"status", ok ? "ok" : "error"},
                {"stopReason", stop_reason},
            };
            (void)peer_.notifyClient("subagent.finished", sub_fin);
            wait_cv_.notify_all();
          }
        }));

    // 2. 子代理新会话创建通知（subagent.started）
    bus_subs_.push_back(deps_.bus->subscribe<agent::SessionCreatedNotice>(
        [this, guard](const agent::SessionCreatedNotice& notice) {
          std::scoped_lock blk(guard->mu);
          if (!guard->alive || !notice.is_subagent || !deps_.session_mgr) return;
          auto hdr = deps_.session_mgr->findKnownHeader(notice.session_id);
          if (!hdr.has_value() || !hdr->parent_session.has_value()) return;
          {
            std::scoped_lock lk(state_mu_);
            if (shutting_down_) return;
            known_subagent_ids_.insert(notice.session_id);
          }
          (void)peer_.notifyClient("subagent.started", {
              {"parentSessionId", *hdr->parent_session},
              {"childSessionId", notice.session_id},
          });
        }));

    // 3. 后台唤醒会话状态同步（session.status）
    bus_subs_.push_back(deps_.bus->subscribe<agent::BackgroundTurnStateNotice>(
        [this, guard](const agent::BackgroundTurnStateNotice& notice) {
          std::scoped_lock blk(guard->mu);
          if (!guard->alive) return;
          notifySessionStatus(notice.session_id, notice.running ? "running" : "idle");
          if (!notice.running) {
            wait_cv_.notify_all();
          }
        }));
  }
}

HarnessSdkServer::~HarnessSdkServer() {
  shutdown();
}

void HarnessSdkServer::notifySessionStatus(std::string_view session_id, std::string_view status_str) {
  {
    std::scoped_lock lk(state_mu_);
    if (shutting_down_) return;
    auto& prev = last_reported_status_[std::string(session_id)];
    if (prev == status_str) return;
    prev = std::string(status_str);
  }
  (void)peer_.notifyClient("session.status", {
      {"sessionId", std::string(session_id)},
      {"status", std::string(status_str)},
  });
}

nlohmann::json HarnessSdkServer::handleRequest(std::string_view method,
                                               const nlohmann::json& params,
                                               std::stop_token stop) {
  if (method == "initialize") return handleInitialize(params);
  if (method == "session/prompt") return handleSessionPrompt(params, stop);
  if (method == "session/query") return handleSessionQuery(params, stop);
  if (method == "session/resume") return handleSessionResume(params);
  if (method == "session/wait") return handleSessionWait(params, stop);
  if (method == "session/working-directory/get") return handleWorkingDirGet(params);
  if (method == "session/working-directory/set") return handleWorkingDirSet(params);
  if (method == "shutdown") return handleShutdown();
  throw JsonRpcErrorException::methodNotFound(
      "unknown DeepSeek Harness SDK runtime method: " + std::string(method));
}

nlohmann::json HarnessSdkServer::handleInitialize(const nlohmann::json& params) {
  if (!params.is_object()) {
    throw JsonRpcErrorException::invalidParams("initialize requires a params object");
  }
  if (!params.contains("cwd") || !params["cwd"].is_string() ||
      params["cwd"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("initialize requires a non-empty cwd string");
  }
  if (!params.contains("provider") || !params["provider"].is_string() ||
      params["provider"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("initialize requires a non-empty provider string");
  }
  if (!params.contains("model") || !params["model"].is_string() ||
      params["model"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("initialize requires a non-empty model string");
  }
  if (params.contains("approvalRequests") && !params["approvalRequests"].is_boolean()) {
    throw JsonRpcErrorException::invalidParams("initialize approvalRequests must be a boolean");
  }
  if (params.contains("reasoningEffort") && !params["reasoningEffort"].is_null()) {
    if (!params["reasoningEffort"].is_string() || params["reasoningEffort"].get<std::string>().empty()) {
      throw JsonRpcErrorException::invalidParams("initialize reasoningEffort must be a non-empty string");
    }
  }
  if (params.contains("maxTokens") && !params["maxTokens"].is_null()) {
    if (!params["maxTokens"].is_number_integer() || params["maxTokens"].get<int64_t>() <= 0) {
      throw JsonRpcErrorException::invalidParams("initialize maxTokens must be a positive integer");
    }
  }

  const std::string provider = params["provider"].get<std::string>();
  const std::string model = params["model"].get<std::string>();
  if (!deps_.providers || !deps_.providers->find(provider)) {
    throw JsonRpcErrorException::internalError("no adapter registered for provider \"" + provider + "\"");
  }

  const std::string resolved_cwd =
      canonicalizeHostDir(std::filesystem::path(utf::utf8ToWide(params["cwd"].get<std::string>())));
  const bool approval_req =
      params.contains("approvalRequests") && params["approvalRequests"].is_boolean() &&
      params["approvalRequests"].get<bool>();
  bool user_questions = false;
  if (params.contains("capabilities") && params["capabilities"].is_object()) {
    const auto& caps = params["capabilities"];
    user_questions = caps.contains("userQuestions") && caps["userQuestions"].is_boolean() &&
                     caps["userQuestions"].get<bool>();
  }
  std::string effort;
  if (params.contains("reasoningEffort") && params["reasoningEffort"].is_string()) {
    effort = params["reasoningEffort"].get<std::string>();
  }
  std::optional<int> max_toks;
  if (params.contains("maxTokens") && params["maxTokens"].is_number_integer()) {
    max_toks = static_cast<int>(params["maxTokens"].get<int64_t>());
  } else if (auto mdef = deps_.providers->findModelDefinition(provider, model)) {
    max_toks = mdef->max_tokens;
  }

  {
    std::scoped_lock lk(state_mu_);
    if (initialized_) {
      throw JsonRpcErrorException::internalError("SDK server is already initialized");
    }
    cwd_ = resolved_cwd;
    provider_ = provider;
    model_ = model;
    reasoning_effort_ = effort;
    max_tokens_ = max_toks;
    approval_requests_ = approval_req;
    user_questions_enabled_ = user_questions;
    initialized_ = true;
  }

  if (deps_.session_mgr) {
    agent::AgentOptions def_opts = deps_.session_mgr->defaultAgentOptions();
    def_opts.selection.provider = provider;
    def_opts.selection.model = model;
    def_opts.selection.reasoning_effort = effort;
    if (max_toks.has_value()) def_opts.selection.max_tokens = *max_toks;
    def_opts.workspace_root = resolved_cwd;
    def_opts.interaction_gate = question_gate_.get();
    if (deps_.auto_compact_tokens > 0) {
      def_opts.context_gov.auto_compact_trigger_tokens = deps_.auto_compact_tokens;
    }
    deps_.session_mgr->setDefaultAgentOptions(std::move(def_opts));
  }

  return {
      {"serverInfo", {
          {"name", "deepseek-harness-sdk-runtime"},
          {"version", DSH_APP_VERSION},
      }},
  };
}

std::optional<std::string> HarnessSdkServer::resolvePromptTimeZone(const nlohmann::json& params) const {
  if (params.contains("timeZone") && !params["timeZone"].is_null()) {
    if (!params["timeZone"].is_string()) {
      throw JsonRpcErrorException::invalidParams("timeZone must be a string");
    }
    const std::string raw = params["timeZone"].get<std::string>();
    auto tz = agent::validateTimeZone(raw);
    if (!tz) {
      throw JsonRpcErrorException::invalidParams(
          "timeZone must be UTC or a valid IANA Area/Location name: " + raw);
    }
    return tz.value();
  }
  const std::string sampled = agent::detectSystemIanaTimeZone();
  if (auto tz = agent::validateTimeZone(sampled); tz) {
    return tz.value();
  }
  return std::nullopt;
}

void HarnessSdkServer::parsePromptContentBlocks(
    const nlohmann::json& blocks_json,
    std::string& out_text,
    std::vector<llm::ContentBlock>& out_extra_blocks) const {
  if (!blocks_json.is_array() || blocks_json.empty()) {
    throw JsonRpcErrorException::invalidParams("contentBlocks must be a non-empty array");
  }
  out_text.clear();
  out_extra_blocks.clear();

  for (const auto& blk : blocks_json) {
    if (!blk.is_object() || !blk.contains("type") || !blk["type"].is_string()) {
      throw JsonRpcErrorException::invalidParams("each contentBlock requires a string type");
    }
    const std::string btype = blk["type"].get<std::string>();
    if (btype == "text") {
      if (!blk.contains("text") || !blk["text"].is_string()) {
        throw JsonRpcErrorException::invalidParams("text contentBlock requires a string text");
      }
      if (!out_text.empty()) out_text.push_back('\n');
      out_text.append(blk["text"].get<std::string>());
    } else if (btype == "image") {
      if (blk.contains("data") && blk["data"].is_string()) {
        if (!deps_.attachment_store) {
          throw JsonRpcErrorException::internalError("SDK image prompt requires an attachment store");
        }
        if (!blk.contains("mimeType") || !blk["mimeType"].is_string()) {
          throw JsonRpcErrorException::invalidParams("image block requires a string mimeType");
        }
        const std::string mime = blk["mimeType"].get<std::string>();
        if (mime != "image/png" && mime != "image/jpeg" &&
            mime != "image/webp" && mime != "image/gif") {
          throw JsonRpcErrorException::invalidParams("unsupported image mimeType: " + mime);
        }
        auto decoded = crypto::fromBase64(blk["data"].get<std::string>());
        if (!decoded.has_value() || decoded->empty()) {
          throw JsonRpcErrorException::invalidParams("invalid base64 image data");
        }
        auto info = compat::inspectImageBytes(*decoded);
        if (!info || info->media_type != mime) {
          throw JsonRpcErrorException::invalidParams("image bytes do not match declared mimeType");
        }
        auto saved_hash = deps_.attachment_store->putBytes(*decoded);
        if (!saved_hash) {
          throw JsonRpcErrorException::internalError(saved_hash.error().message);
        }
        llm::ContentBlock cb;
        cb.type = llm::ContentBlock::Type::Image;
        cb.image_media_type = info->media_type;
        cb.image_hash = compat::canonicalAttachmentId(saved_hash.value());
        cb.image_width = info->width;
        cb.image_height = info->height;
        cb.file_bytes = info->bytes;
        out_extra_blocks.push_back(std::move(cb));
      } else if (blk.contains("attachment") && blk["attachment"].is_object()) {
        const auto& att = blk["attachment"];
        std::string raw_id;
        if (att.contains("attachmentId")) {
          if (!att["attachmentId"].is_string()) {
            throw JsonRpcErrorException::invalidParams("image attachment.attachmentId must be a string");
          }
          raw_id = att["attachmentId"].get<std::string>();
        } else if (att.contains("id")) {
          if (!att["id"].is_string()) {
            throw JsonRpcErrorException::invalidParams("image attachment.id must be a string");
          }
          raw_id = att["id"].get<std::string>();
        }
        const std::string hex = compat::bareAttachmentHex(raw_id);
        if (hex.empty()) {
          throw JsonRpcErrorException::invalidParams(
              "image attachment requires a valid 64-character sha256 hex id");
        }
        std::string media_type = "image/png";
        if (att.contains("mediaType")) {
          if (!att["mediaType"].is_string()) {
            throw JsonRpcErrorException::invalidParams("image attachment.mediaType must be a string");
          }
          media_type = att["mediaType"].get<std::string>();
        }
        int width = 0;
        if (att.contains("width")) {
          if (!att["width"].is_number_integer()) {
            throw JsonRpcErrorException::invalidParams("image attachment.width must be an integer");
          }
          width = att["width"].get<int>();
        }
        int height = 0;
        if (att.contains("height")) {
          if (!att["height"].is_number_integer()) {
            throw JsonRpcErrorException::invalidParams("image attachment.height must be an integer");
          }
          height = att["height"].get<int>();
        }
        int64_t file_bytes = 0;
        if (att.contains("bytes")) {
          if (!att["bytes"].is_number_integer()) {
            throw JsonRpcErrorException::invalidParams("image attachment.bytes must be an integer");
          }
          file_bytes = att["bytes"].get<int64_t>();
        }
        llm::ContentBlock cb;
        cb.type = llm::ContentBlock::Type::Image;
        cb.image_media_type = std::move(media_type);
        cb.image_hash = "sha256:" + hex;
        cb.image_width = width;
        cb.image_height = height;
        cb.file_bytes = file_bytes;
        if ((cb.file_bytes <= 0 || cb.image_width <= 0 || cb.image_height <= 0) && deps_.attachment_store) {
          if (auto raw = deps_.attachment_store->getBytes(hex); raw && !raw.value().empty()) {
            cb.file_bytes = static_cast<int64_t>(raw.value().size());
            if (auto info = compat::inspectImageBytes(raw.value())) {
              cb.image_media_type = info->media_type;
              cb.image_width = info->width;
              cb.image_height = info->height;
            }
          }
        }
        out_extra_blocks.push_back(std::move(cb));
      } else {
        throw JsonRpcErrorException::invalidParams("image block requires base64 data or attachment ref");
      }
    } else {
      throw JsonRpcErrorException::invalidParams("unsupported prompt contentBlock type: " + btype);
    }
  }
}

nlohmann::json HarnessSdkServer::handleSessionPrompt(const nlohmann::json& params,
                                                     std::stop_token /*stop*/) {
  {
    std::scoped_lock lk(state_mu_);
    if (!initialized_) throw JsonRpcErrorException::internalError("SDK server is not initialized");
    if (shutting_down_) throw JsonRpcErrorException::internalError("SDK server is shutting down");
  }
  if (!params.contains("sessionId") || !params["sessionId"].is_string() ||
      params["sessionId"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("session/prompt requires a non-empty sessionId");
  }
  const auto tz = resolvePromptTimeZone(params);
  std::string prompt_text;
  std::vector<llm::ContentBlock> extra_blocks;
  parsePromptContentBlocks(params.value("contentBlocks", nlohmann::json()), prompt_text, extra_blocks);

  const std::string sid = params["sessionId"].get<std::string>();
  auto rec = getOrCreateSession(sid);

  nlohmann::json source = {{"kind", "user"}};
  if (tz.has_value()) source["clientTimeZone"] = *tz;

  const std::string msg_id = rec->loop->enqueueMessageWithSource(
      std::move(prompt_text), std::move(source), agent::InboxTarget::NextTurn, std::move(extra_blocks));
  scheduleTurnExecution(rec);
  return {{"messageId", msg_id}};
}

nlohmann::json HarnessSdkServer::handleSessionQuery(const nlohmann::json& params,
                                                    std::stop_token stop) {
  {
    std::scoped_lock lk(state_mu_);
    if (!initialized_) throw JsonRpcErrorException::internalError("SDK server is not initialized");
    if (shutting_down_) throw JsonRpcErrorException::internalError("SDK server is shutting down");
  }
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string() ||
      params["sessionId"].get<std::string>().empty() || !params.contains("contentBlocks")) {
    throw JsonRpcErrorException::invalidParams(
        "session/query requires a non-empty sessionId and contentBlocks");
  }
  for (const auto& [k, _] : params.items()) {
    if (k != "sessionId" && k != "contentBlocks" && k != "timeZone") {
      throw JsonRpcErrorException::invalidParams("unknown session/query parameter: " + k);
    }
  }
  (void)resolvePromptTimeZone(params);

  std::string prompt_text;
  std::vector<llm::ContentBlock> extra_blocks;
  parsePromptContentBlocks(params["contentBlocks"], prompt_text, extra_blocks);
  const std::string sid = params["sessionId"].get<std::string>();

  std::string trimmed = prompt_text;
  while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
    trimmed.erase(trimmed.begin());
  }
  if (!trimmed.empty() && trimmed.front() == '/' && deps_.slash_commands) {
    auto rec = getOrCreateSession(sid);
    if (auto dispatched = deps_.slash_commands->tryDispatch(trimmed, rec->loop->makeSessionRef());
        dispatched.has_value()) {
      if (!*dispatched) {
        throw JsonRpcErrorException::internalError(dispatched->error().message);
      }
      const std::string cmd_id = "cmd_" + crypto::randomUuidV4();
      const auto& out = dispatched->value();
      if (out.kind == agent::SlashCommandOutcome::Kind::HandledLocally) {
        nlohmann::json res_obj = {{"kind", "success"}};
        if (!out.message_or_prompt.empty()) res_obj["text"] = out.message_or_prompt;
        nlohmann::json execution = {
            {"commandId", cmd_id},
            {"result", std::move(res_obj)},
        };
        (void)peer_.notifyClient("session.query.completed", {
            {"sessionId", sid},
            {"commandId", cmd_id},
            {"finalResponse", out.message_or_prompt},
            {"finishReason", "completed"},
        });
        return {{"kind", "command"}, {"execution", std::move(execution)}};
      }

      (void)rec->loop->enqueueMessage(
          out.message_or_prompt, agent::InboxTarget::NextTurn, std::move(extra_blocks));
      {
        std::scoped_lock lk(state_mu_);
        rec->pending_query_cmd_ids.push_back(cmd_id);
      }
      scheduleTurnExecution(rec);
      return {
          {"kind", "command"},
          {"execution", {{"commandId", cmd_id}, {"result", {{"kind", "success"}}}}},
      };
    }
  }

  auto prompt_res = handleSessionPrompt(params, stop);
  prompt_res["kind"] = "prompt";
  return prompt_res;
}

nlohmann::json HarnessSdkServer::handleSessionResume(const nlohmann::json& params) {
  {
    std::scoped_lock lk(state_mu_);
    if (!initialized_) throw JsonRpcErrorException::internalError("SDK server is not initialized");
    if (shutting_down_) throw JsonRpcErrorException::internalError("SDK server is shutting down");
  }
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string() ||
      params["sessionId"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("session/resume requires a non-empty sessionId string");
  }
  for (const auto& [k, _] : params.items()) {
    if (k != "sessionId" && k != "permissionMode") {
      throw JsonRpcErrorException::invalidParams("unknown session/resume parameter: " + k);
    }
  }
  std::optional<std::string> perm_mode;
  if (params.contains("permissionMode") && !params["permissionMode"].is_null()) {
    if (!params["permissionMode"].is_string() || params["permissionMode"].get<std::string>().empty()) {
      throw JsonRpcErrorException::invalidParams("session/resume permissionMode must be a non-empty string");
    }
    perm_mode = params["permissionMode"].get<std::string>();
    if (!parsePermissionModePreset(*perm_mode).has_value()) {
      throw JsonRpcErrorException::invalidParams("unknown permissionMode preset: " + *perm_mode);
    }
  }

  const std::string sid = params["sessionId"].get<std::string>();
  {
    std::scoped_lock lk(state_mu_);
    if (sessions_.contains(sid)) {
      throw JsonRpcErrorException::internalError("SDK session is already open: " + sid);
    }
  }
  (void)openOrResumeSession(sid, true, perm_mode);
  return nlohmann::json::object();
}

nlohmann::json HarnessSdkServer::handleSessionWait(const nlohmann::json& params,
                                                   std::stop_token stop) {
  if (!params.contains("sessionId") || !params["sessionId"].is_string()) {
    throw JsonRpcErrorException::invalidParams("session/wait requires a sessionId string");
  }
  const std::string sid = params["sessionId"].get<std::string>();

  std::shared_ptr<OwnedSessionRecord> rec;
  {
    std::scoped_lock lk(state_mu_);
    if (!initialized_) throw JsonRpcErrorException::internalError("SDK server is not initialized");
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) {
      throw JsonRpcErrorException::internalError("unknown SDK session: " + sid);
    }
    rec = it->second;
  }

  for (;;) {
    if (stop.stop_requested() || lifetime_stop_.stop_requested()) {
      throw JsonRpcErrorException::internalError("session/wait cancelled");
    }
    const auto seq_before = rec->loop->nextSeq();
    const bool root_idle = !rec->loop->isActivelyRunning();
    const bool children_busy = hasActiveDescendantWork(sid);
    const auto seq_after = rec->loop->nextSeq();

    if (root_idle && !children_busy && seq_before == seq_after) {
      std::scoped_lock lk(state_mu_);
      if (!rec->turn_scheduled) {
        if (rec->unrecovered_error.has_value()) {
          throw JsonRpcErrorException::internalError(*rec->unrecovered_error);
        }
        return nlohmann::json::object();
      }
    }

    std::unique_lock lk(state_mu_);
    wait_cv_.wait_for(lk, std::chrono::milliseconds(40));
  }
}

nlohmann::json HarnessSdkServer::handleWorkingDirGet(const nlohmann::json& params) {
  if (!params.contains("sessionId") || !params["sessionId"].is_string() ||
      params["sessionId"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("working-directory requests require a non-empty sessionId");
  }
  auto rec = getOrCreateSession(params["sessionId"].get<std::string>());
  std::string cwd;
  {
    std::scoped_lock lk(state_mu_);
    cwd = rec->effective_cwd;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(std::filesystem::path(utf::utf8ToWide(cwd)), ec)) {
    std::scoped_lock lk(state_mu_);
    rec->effective_cwd = rec->origin_cwd;
    cwd = rec->effective_cwd;
  }
  return {{"cwd", cwd}};
}

nlohmann::json HarnessSdkServer::handleWorkingDirSet(const nlohmann::json& params) {
  if (!params.contains("sessionId") || !params["sessionId"].is_string() ||
      params["sessionId"].get<std::string>().empty() ||
      !params.contains("path") || !params["path"].is_string()) {
    throw JsonRpcErrorException::invalidParams("working-directory set requires sessionId and path");
  }
  const std::string sid = params["sessionId"].get<std::string>();
  const std::string raw_path = params["path"].get<std::string>();
  auto rec = getOrCreateSession(sid);

  std::filesystem::path base_dir;
  {
    std::scoped_lock lk(state_mu_);
    base_dir = std::filesystem::path(utf::utf8ToWide(rec->effective_cwd));
  }
  std::filesystem::path target_p(utf::utf8ToWide(raw_path));
  if (target_p.is_relative()) {
    target_p = base_dir / target_p;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(target_p, ec)) {
    throw JsonRpcErrorException::invalidParams("working directory does not exist: " + raw_path);
  }
  const std::string resolved_cwd = canonicalizeHostDir(target_p);
  {
    std::scoped_lock lk(state_mu_);
    rec->effective_cwd = resolved_cwd;
  }
  if (deps_.worlds) {
    deps_.worlds->bindSessionWorld(
        sid, std::make_shared<exec::LocalWorld>(
                 std::filesystem::path(utf::utf8ToWide(resolved_cwd)), rec->loop->sandboxMode()));
  }
  rec->loop->setWorkspaceRoot(resolved_cwd);
  return {{"cwd", resolved_cwd}};
}

nlohmann::json HarnessSdkServer::handleShutdown() {
  shutdown();
  peer_.requestStopAfterReply();
  return nlohmann::json::object();
}

std::shared_ptr<HarnessSdkServer::OwnedSessionRecord> HarnessSdkServer::getOrCreateSession(
    const std::string& session_id) {
  {
    std::scoped_lock lk(state_mu_);
    if (auto it = sessions_.find(session_id); it != sessions_.end()) {
      return it->second;
    }
  }
  const bool exists_on_disk = deps_.session_mgr && deps_.session_mgr->findKnownLogPath(session_id).has_value();
  return openOrResumeSession(session_id, exists_on_disk);
}

std::shared_ptr<HarnessSdkServer::OwnedSessionRecord> HarnessSdkServer::openOrResumeSession(
    const std::string& session_id,
    bool must_exist,
    std::optional<std::string> permission_mode) {
  agent::AgentOptions opts;
  std::string base_cwd;
  {
    std::scoped_lock lk(state_mu_);
    if (!initialized_) throw JsonRpcErrorException::internalError("SDK server is not initialized");
    if (shutting_down_) throw JsonRpcErrorException::internalError("SDK server is shutting down");
    base_cwd = cwd_;
    opts.selection.provider = provider_;
    opts.selection.model = model_;
    opts.selection.reasoning_effort = reasoning_effort_;
    if (max_tokens_.has_value()) opts.selection.max_tokens = *max_tokens_;
    if (deps_.auto_compact_tokens > 0) {
      opts.context_gov.auto_compact_trigger_tokens = deps_.auto_compact_tokens;
    }
    opts.workspace_root = base_cwd;
    opts.disable_progress_updates = deps_.disable_progress_updates;
    opts.interaction_gate = question_gate_.get();
  }

  if (deps_.session_mgr) {
    (void)deps_.session_mgr->refreshSummaries();
  }

  std::shared_ptr<agent::AgentLoop> loop;
  std::string session_cwd = base_cwd;

  if (must_exist) {
    auto known_hdr = deps_.session_mgr ? deps_.session_mgr->findKnownHeader(session_id) : std::nullopt;
    auto log_path = deps_.session_mgr ? deps_.session_mgr->findKnownLogPath(session_id) : std::nullopt;
    if (!known_hdr.has_value() || !log_path.has_value()) {
      throw JsonRpcErrorException::internalError("session does not exist: " + session_id);
    }
    if (known_hdr->origin.has_value() && *known_hdr->origin == "subagent") {
      throw JsonRpcErrorException::internalError(
          "subagent session \"" + session_id + "\" cannot be resumed directly");
    }
    if (known_hdr->cwd.has_value() && !known_hdr->cwd->empty()) {
      session_cwd = *known_hdr->cwd;
      opts.workspace_root = session_cwd;
    }
    auto attached = deps_.session_mgr->attachForWrite(*log_path, opts);
    if (!attached) {
      throw JsonRpcErrorException::internalError(attached.error().message);
    }
    loop = attached.value();
    loop->setModelSelection(opts.selection);
    if (permission_mode.has_value()) {
      if (auto sm = parsePermissionModePreset(*permission_mode)) {
        loop->setSandboxMode(*sm);
      }
    }
  } else {
    compat::SessionHeader hdr;
    hdr.id = session_id;
    hdr.created_at_ms = nowEpochMs();
    hdr.cwd = base_cwd;
    auto created = deps_.session_mgr->createAndAttach(hdr, opts);
    if (!created) {
      throw JsonRpcErrorException::internalError(created.error().message);
    }
    loop = created.value();
  }

  deps_.session_mgr->pinSession(session_id);

  auto rec = std::make_shared<OwnedSessionRecord>();
  rec->session_id = session_id;
  rec->loop = loop;
  rec->effective_cwd = session_cwd;
  rec->origin_cwd = session_cwd;
  bindSessionCallbacks(rec);

  {
    std::scoped_lock lk(state_mu_);
    auto [it, inserted] = sessions_.emplace(session_id, rec);
    if (!inserted) {
      deps_.session_mgr->unpinSession(session_id);
      return it->second;
    }
  }
  return rec;
}

void HarnessSdkServer::bindSessionCallbacks(const std::shared_ptr<OwnedSessionRecord>& rec) {
  const std::string sid = rec->session_id;
  rec->stream_sub_id = rec->loop->subscribeStream([this, sid](const agent::StreamUpdate&) {
    // 流式输出期间确保上报 running 状态（含 Maintenance 阶段亦映射为 running）
    notifySessionStatus(sid, "running");
  });

  rec->loop->setApprovalCallback(
      [this, sid](const agent::ToolPreExecuteContext& pre, std::string& deny_reason) -> bool {
        bool ask_client = false;
        {
          std::scoped_lock lk(state_mu_);
          ask_client = approval_requests_ && !shutting_down_;
        }
        if (!ask_client) {
          return true;
        }
        if (!pre.is_mutating && pre.decision != agent::ApprovalDecision::AskUser) {
          return true;
        }
        nlohmann::json req = {
            {"sessionId", sid},
            {"toolName", pre.tool_name},
        };
        if (!pre.call_id.empty()) req["callId"] = pre.call_id;
        if (!pre.block_reason.empty()) req["reason"] = pre.block_reason;

        auto res = peer_.callClient("approval/request", std::move(req), lifetime_stop_.get_token());
        if (!res) {
          deny_reason = res.error().message;
          return false;
        }
        const std::string outcome =
            (res->is_object() && res->contains("outcome") && (*res)["outcome"].is_string())
                ? (*res)["outcome"].get<std::string>()
                : std::string{};
        if (outcome == "allowed-once") {
          return true;
        }
        deny_reason = outcome == "cancelled" ? "Approval cancelled by SDK client"
                                             : "Operation rejected by SDK client";
        return false;
      });
}

void HarnessSdkServer::scheduleTurnExecution(const std::shared_ptr<OwnedSessionRecord>& rec) {
  auto flushCompletedQueries = [this, rec]() {
    std::vector<std::string> done_cmds;
    {
      std::scoped_lock lk(state_mu_);
      if (shutting_down_ || rec->pending_query_cmd_ids.empty()) return;
      done_cmds.swap(rec->pending_query_cmd_ids);
    }
    std::string final_text;
    std::string finish_reason = "completed";
    // 直接从内存活跃事件逆序提取末轮终态与文本，避免全量历史快照拷贝和磁盘回读
    rec->loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
        if (finish_reason == "completed" && it->type == "turn/end" && it->data.contains("reason") &&
            it->data["reason"].is_object()) {
          finish_reason = it->data["reason"].value("kind", "completed");
        }
        if (final_text.empty() && it->type == "assistant/message" &&
            it->data.contains("message") && it->data["message"].contains("content") &&
            it->data["message"]["content"].is_array()) {
          for (const auto& b : it->data["message"]["content"]) {
            if (b.is_object() && b.value("type", "") == "text") {
              final_text += b.value("text", "");
            }
          }
        }
        if (!final_text.empty()) break;
      }
    });
    for (const auto& cid : done_cmds) {
      (void)peer_.notifyClient("session.query.completed", {
          {"sessionId", rec->session_id},
          {"commandId", cid},
          {"finalResponse", final_text},
          {"finishReason", finish_reason},
      });
    }
  };

  {
    std::scoped_lock lk(state_mu_);
    if (shutting_down_ || rec->turn_scheduled) return;
    rec->turn_scheduled = true;
    if (deps_.turn_pool) ++active_bg_tasks_;
  }
  notifySessionStatus(rec->session_id, "running");

  if (!deps_.turn_pool) {
    (void)rec->loop->runPendingTurns(lifetime_stop_.get_token());
    flushCompletedQueries();
    {
      std::scoped_lock lk(state_mu_);
      rec->turn_scheduled = false;
    }
    notifySessionStatus(rec->session_id, "idle");
    wait_cv_.notify_all();
    return;
  }

  std::shared_ptr<void> task_guard(nullptr, [this, rec](void*) noexcept {
    std::scoped_lock lk(state_mu_);
    rec->turn_scheduled = false;
    if (active_bg_tasks_ > 0) --active_bg_tasks_;
    wait_cv_.notify_all();
  });

  deps_.turn_pool->post([this, rec, flushCompletedQueries, guard = std::move(task_guard)]() {
    const auto tid = std::this_thread::get_id();
    {
      std::scoped_lock lk(state_mu_);
      bg_threads_.insert(tid);
    }
    for (;;) {
      (void)rec->loop->runPendingTurns(lifetime_stop_.get_token());
      flushCompletedQueries();
      std::scoped_lock lk(state_mu_);
      if (shutting_down_ || rec->loop->wasLastTurnCancelled() || !rec->loop->hasPendingTurnWork()) {
        rec->turn_scheduled = false;
        break;
      }
    }
    if (!rec->loop->isActivelyRunning()) {
      notifySessionStatus(rec->session_id, "idle");
    }
    {
      std::scoped_lock lk(state_mu_);
      if (auto it = bg_threads_.find(tid); it != bg_threads_.end()) {
        bg_threads_.erase(it);
      }
    }
  });
}

bool HarnessSdkServer::ownsOrDescendsFromOwned(std::string_view session_id) const {
  const std::string root_id = deps_.session_mgr
                                  ? deps_.session_mgr->resolveRootSessionId(session_id)
                                  : std::string(session_id);
  std::scoped_lock lk(state_mu_);
  return sessions_.contains(std::string(session_id)) || sessions_.contains(root_id);
}

bool HarnessSdkServer::hasActiveDescendantWork(std::string_view root_session_id) const {
  if (!deps_.session_mgr) return false;
  std::vector<std::string> child_ids;
  {
    std::scoped_lock lk(state_mu_);
    child_ids.assign(known_subagent_ids_.begin(), known_subagent_ids_.end());
  }
  for (const auto& cid : child_ids) {
    if (deps_.session_mgr->resolveRootSessionId(cid) != root_session_id) continue;
    if (auto live = deps_.session_mgr->findLiveSession(cid)) {
      if (live->isActivelyRunning()) {
        return true;
      }
    }
  }
  return false;
}

void HarnessSdkServer::shutdown() {
  std::vector<std::shared_ptr<OwnedSessionRecord>> owned;
  bool first_shutdown = false;
  {
    std::scoped_lock lk(state_mu_);
    if (!shutting_down_) {
      shutting_down_ = true;
      first_shutdown = true;
      for (auto& [_, rec] : sessions_) {
        owned.push_back(rec);
      }
      sessions_.clear();
    }
  }

  if (first_shutdown) {
    lifetime_stop_.request_stop();
    if (bus_guard_) {
      std::scoped_lock blk(bus_guard_->mu);
      bus_guard_->alive = false;
    }
    bus_subs_.clear();

    if (deps_.session_mgr) {
      deps_.session_mgr->setInteractionGate(nullptr);
      auto def_opts = deps_.session_mgr->defaultAgentOptions();
      def_opts.interaction_gate = nullptr;
      deps_.session_mgr->setDefaultAgentOptions(std::move(def_opts));
    }

    for (const auto& rec : owned) {
      if (rec->stream_sub_id != 0) {
        rec->loop->unsubscribeStream(rec->stream_sub_id);
        rec->stream_sub_id = 0;
      }
      rec->loop->setApprovalCallback(nullptr);
      rec->loop->setInteractionGate(nullptr);
      rec->loop->cancel({agent::AgentCancelCause::Kind::Disposed, "SDK server shutdown"});
      if (deps_.session_mgr) {
        deps_.session_mgr->unpinSession(rec->session_id);
      }
    }
    wait_cv_.notify_all();
  }

  const auto self_tid = std::this_thread::get_id();
  std::unique_lock lk(state_mu_);
  wait_cv_.wait(lk, [&]() {
    return active_bg_tasks_ == 0 || bg_threads_.contains(self_tid);
  });
}

}  // namespace dsh::proto::rpc
