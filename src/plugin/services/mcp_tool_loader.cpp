#include "plugin/services/mcp_tool_loader.h"

#include "base/crypto.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <utility>

namespace dsh::plugin {

namespace {

std::string safeJsonStr(const nlohmann::json& obj, const char* key, std::string fallback = {}) {
  if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
    return obj[key].get<std::string>();
  }
  return fallback;
}

// 远端 MCP 工具适配器（与 proto/mcp_client.cpp 的 McpToolAdapter 保持完全一致契约）：
// - 统一输出 { content, structuredContent? } 的 outputSchema
// - 完整透传多模态附件（extra_blocks）与 PTC 模式去 base64 后的 program_value
class McpRemoteToolAdapter final : public agent::ITool {
public:
  McpRemoteToolAdapter(std::shared_ptr<proto::McpClient> client,
                       std::string qualified_name,
                       proto::McpToolDef def)
      : client_(std::move(client)),
        qualified_name_(std::move(qualified_name)),
        def_(std::move(def)) {}

  llm::ToolSchema schema() const override {
    return {
        qualified_name_,
        "[MCP:" + client_->serverName() + "] " + def_.description,
        def_.input_schema,
    };
  }

  nlohmann::json outputSchema() const override {
    const bool has_structured = def_.output_schema.is_object() && !def_.output_schema.empty();
    nlohmann::json required = has_structured
                                  ? nlohmann::json::array({"content", "structuredContent"})
                                  : nlohmann::json::array({"content"});
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {
             {"content",
              {{"type", "array"},
               {"items", nlohmann::json::object()},
               {"description", "MCP content blocks in order."}}},
             {"structuredContent", has_structured ? def_.output_schema : nlohmann::json::object()},
         }},
        {"required", std::move(required)},
    };
  }

  bool isMutating() const noexcept override { return !def_.read_only_hint; }

  int64_t defaultTimeoutMs() const noexcept override {
    return client_ ? (client_->toolCallTimeoutMs() + 15'000) : 75'000;
  }

  agent::ToolResult execute(const nlohmann::json& args,
                            const agent::ToolExecutionContext& ctx) override {
    auto res = client_->callToolRich(def_.name, args, ctx.stop);
    if (!res) return {res.error().message, true, std::nullopt};

    agent::ToolResult tr;
    tr.output = std::move(res.value().text);
    tr.is_error = res.value().is_error;
    tr.meta = nlohmann::json{{"mcpServer", client_->serverName()}, {"tool", def_.name}};

    std::vector<nlohmann::json> stored_image_refs;
    if (ctx.attachments) {
      stored_image_refs.reserve(res.value().images.size());
      for (const auto& img : res.value().images) {
        if (img.bytes.empty()) {
          stored_image_refs.push_back(nullptr);
          continue;
        }
        if (auto sha = ctx.attachments->putBytes(img.bytes); sha) {
          const std::string canonical_id = compat::canonicalAttachmentId(sha.value());
          llm::ContentBlock blk;
          blk.type = llm::ContentBlock::Type::Image;
          blk.image_hash = canonical_id;
          blk.image_media_type = img.mime_type.empty() ? "image/png" : img.mime_type;
          blk.file_bytes = static_cast<int64_t>(img.bytes.size());
          nlohmann::json ref = {
              {"attachmentId", canonical_id},
              {"mediaType", blk.image_media_type},
              {"bytes", blk.file_bytes},
          };
          if (auto info = compat::inspectImageBytes(img.bytes); info.has_value()) {
            blk.image_media_type = info->media_type;
            blk.image_width = info->width;
            blk.image_height = info->height;
            blk.file_bytes = info->bytes;
            ref["mediaType"] = info->media_type;
            ref["width"] = info->width;
            ref["height"] = info->height;
          }
          stored_image_refs.push_back(std::move(ref));
          tr.extra_blocks.push_back(std::move(blk));
        } else {
          stored_image_refs.push_back(nullptr);
        }
      }
    }

    if (ctx.for_program && !tr.is_error) {
      nlohmann::json content_blocks = nlohmann::json::array();
      if (res.value().raw_content.is_array() && !res.value().raw_content.empty()) {
        size_t img_idx = 0;
        for (const auto& blk : res.value().raw_content) {
          if (blk.is_object() && safeJsonStr(blk, "type") == "image" && blk.contains("data")) {
            nlohmann::json slim = {
                {"type", "image"},
                {"mimeType", safeJsonStr(blk, "mimeType", "image/png")},
            };
            bool valid_b64 = false;
            if (blk["data"].is_string()) {
              auto decoded = crypto::fromBase64(blk["data"].get<std::string>());
              valid_b64 = decoded.has_value() && !decoded->empty();
            }
            if (valid_b64) {
              if (img_idx < stored_image_refs.size() && stored_image_refs[img_idx].is_object()) {
                slim["attachment"] = stored_image_refs[img_idx];
              }
              ++img_idx;
            }
            content_blocks.push_back(std::move(slim));
          } else {
            content_blocks.push_back(blk);
          }
        }
      } else {
        content_blocks.push_back({{"type", "text"}, {"text", tr.output}});
      }
      nlohmann::json pv = {{"content", std::move(content_blocks)}};
      if (!res.value().structured_content.is_null()) {
        pv["structuredContent"] = res.value().structured_content;
      }
      tr.program_value = std::move(pv);
    }
    return tr;
  }

private:
  std::shared_ptr<proto::McpClient> client_;
  std::string qualified_name_;
  proto::McpToolDef def_;
};

std::string renderCatalogFromState(const std::string& server_name,
                                   const std::string& loader_tool_name,
                                   size_t max_len,
                                   const std::unordered_map<std::string, std::string>& raw_to_desc) {
  if (raw_to_desc.empty()) return {};

  std::vector<std::pair<std::string, std::string>> sorted;
  sorted.reserve(raw_to_desc.size());
  for (const auto& [raw, desc] : raw_to_desc) {
    sorted.emplace_back(raw, desc);
  }
  std::sort(sorted.begin(), sorted.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

  std::ostringstream ss;
  ss << "### On-demand tools from MCP server " << server_name << "\n\n"
     << "These tools are not in your tool list. Before calling one, load it with "
     << loader_tool_name << ".\n\n";
  for (size_t i = 0; i < sorted.size(); ++i) {
    if (i > 0) ss << '\n';
    const std::string summary = McpToolLoader::formatCatalogSummary(sorted[i].second, max_len);
    if (summary.empty()) {
      ss << "- " << sorted[i].first;
    } else {
      ss << "- " << sorted[i].first << ": " << summary;
    }
  }
  return ss.str();
}

}  // namespace

// 按需工具加载器工具 mcp__<server>__load_tools：
// - isConcurrencySafe() 返回 false 强制独占屏障，确保同 Step 后续调用立即见到新工具
// - 全有或全无参数校验；成功后将规范工具名写入 meta.loadedTools 并显式赋 program_value = output
class McpToolLoader::LoadToolsTool final : public agent::ITool {
public:
  explicit LoadToolsTool(std::shared_ptr<SharedState> state) : state_(std::move(state)) {}

  llm::ToolSchema schema() const override {
    return {
        state_->loader_tool_name,
        "Add tools from MCP server " + state_->server_name +
            " to your tool list. The system prompt lists them under "
            "\"On-demand tools from MCP server " +
            state_->server_name + "\".",
        {
            {"type", "object"},
            {"properties",
             {
                 {"tools",
                  {
                      {"type", "array"},
                      {"items", {{"type", "string"}}},
                      {"description", "Tool names exactly as that list shows them."},
                  }},
             }},
            {"required", nlohmann::json::array({"tools"})},
        },
    };
  }

  nlohmann::json outputSchema() const override { return nlohmann::json{{"type", "string"}}; }

  // 加载器本身不修改工作区，免触发写审批，但必须独占屏障使同批后续调用立即可见新加载工具
  bool isMutating() const noexcept override { return false; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }

  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return state_->active_generation.load(std::memory_order_acquire) != 0;
  }

  std::string promptGuidance() const override {
    std::unordered_map<std::string, std::string> snap;
    {
      std::scoped_lock lk(state_->mu);
      if (state_->active_generation.load(std::memory_order_acquire) == 0) return {};
      for (const auto& [raw, entry] : state_->offered_by_raw) {
        snap.emplace(raw, entry.description);
      }
    }
    return renderCatalogFromState(state_->server_name, state_->loader_tool_name,
                                  state_->catalog_desc_max_len, snap);
  }

  agent::ToolResult execute(const nlohmann::json& args,
                            const agent::ToolExecutionContext&) override {
    if (!args.is_object() || !args.contains("tools") || !args["tools"].is_array()) {
      return {state_->loader_tool_name + " requires a \"tools\" array of tool names", true};
    }
    const auto& arr = args["tools"];
    if (arr.empty()) {
      return {state_->loader_tool_name + " requires at least one tool name", true};
    }

    std::vector<std::string> requested;
    requested.reserve(arr.size());
    for (const auto& item : arr) {
      if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
        return {state_->loader_tool_name + " requires non-empty string tool names", true};
      }
      requested.push_back(item.get<std::string>());
    }

    // 读取当前代目录快照并执行全有或全无校验
    std::unordered_map<std::string, std::string> raw_to_qualified;
    {
      std::scoped_lock lk(state_->mu);
      if (state_->active_generation.load(std::memory_order_acquire) == 0) {
        return {"MCP server " + state_->server_name + " is not currently offering any tools", true};
      }
      for (const auto& [raw, entry] : state_->offered_by_raw) {
        raw_to_qualified.emplace(raw, entry.qualified_name);
      }
    }

    std::vector<std::string> unknown;
    for (const auto& raw : requested) {
      if (!raw_to_qualified.contains(raw)) {
        unknown.push_back(raw);
      }
    }
    if (!unknown.empty()) {
      std::ostringstream err;
      err << "MCP server " << state_->server_name << " does not offer ";
      for (size_t i = 0; i < unknown.size(); ++i) {
        if (i > 0) err << ", ";
        err << '"' << unknown[i] << '"';
      }
      err << "; use names from its on-demand tool list";
      return {err.str(), true};
    }

    std::vector<std::string> loaded_qualified;
    std::unordered_set<std::string> seen;
    loaded_qualified.reserve(requested.size());
    for (const auto& raw : requested) {
      if (seen.insert(raw).second) {
        loaded_qualified.push_back(raw_to_qualified.at(raw));
      }
    }

    std::ostringstream out;
    out << "Loaded: ";
    for (size_t i = 0; i < loaded_qualified.size(); ++i) {
      if (i > 0) out << ", ";
      out << loaded_qualified[i];
    }
    out << '.';

    agent::ToolResult tr;
    tr.output = out.str();
    tr.is_error = false;
    tr.meta = nlohmann::json{
        {"mcpServer", state_->server_name},
        {"loadedTools", loaded_qualified},
    };
    // 显式赋值 program_value 为纯文本输出，防止 PtcCallBridge 摊平 meta 污染返回值
    tr.program_value = tr.output;
    return tr;
  }

private:
  std::shared_ptr<SharedState> state_;
};

// 受控按需远端 MCP 工具：仅当所属代际存活且会话已通过 load_tools 加载时对模型可见
class McpToolLoader::OnDemandMcpTool final : public agent::ITool {
public:
  OnDemandMcpTool(std::shared_ptr<SharedState> state,
                  uint64_t generation,
                  std::string qualified_name,
                  std::shared_ptr<agent::ITool> inner)
      : state_(std::move(state)),
        generation_(generation),
        qualified_name_(std::move(qualified_name)),
        inner_(std::move(inner)) {}

  llm::ToolSchema schema() const override { return inner_->schema(); }
  llm::ToolSchema schemaFor(const agent::ToolActivationContext& ctx) const override {
    return inner_->schemaFor(ctx);
  }
  nlohmann::json outputSchema() const override { return inner_->outputSchema(); }
  bool isMutating() const noexcept override { return inner_->isMutating(); }
  bool isConcurrencySafe(const nlohmann::json& args) const noexcept override {
    return inner_->isConcurrencySafe(args);
  }
  bool spawnsNestedTurn() const noexcept override { return inner_->spawnsNestedTurn(); }
  int64_t defaultTimeoutMs() const noexcept override { return inner_->defaultTimeoutMs(); }
  int64_t defaultTimeoutMs(const agent::ToolActivationContext& ctx) const noexcept override {
    return inner_->defaultTimeoutMs(ctx);
  }
  int64_t maxTimeoutMs() const noexcept override { return inner_->maxTimeoutMs(); }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    if (state_->active_generation.load(std::memory_order_acquire) != generation_) {
      return false;
    }
    try {
      return act.loaded_mcp_tools.contains(qualified_name_);
    } catch (...) {
      return false;
    }
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args,
                                      std::string_view workspace_root) const override {
    return inner_->presentCall(args, workspace_root);
  }

  agent::ToolResult execute(const nlohmann::json& args,
                            const agent::ToolExecutionContext& ctx) override {
    return inner_->execute(args, ctx);
  }

private:
  std::shared_ptr<SharedState> state_;
  uint64_t generation_ = 0;
  std::string qualified_name_;
  std::shared_ptr<agent::ITool> inner_;
};

McpToolLoader::McpToolLoader(std::shared_ptr<agent::ToolRegistry> registry,
                             std::string server_name,
                             std::string tool_loading,
                             size_t catalog_desc_max_len)
    : registry_(std::move(registry)),
      server_name_(std::move(server_name)),
      on_demand_(tool_loading == "on-demand"),
      loader_tool_name_(proto::McpClient::formatQualifiedToolName(server_name_, "load_tools")),
      state_(std::make_shared<SharedState>()) {
  state_->server_name = server_name_;
  state_->loader_tool_name = loader_tool_name_;
  state_->catalog_desc_max_len = std::max<size_t>(4, catalog_desc_max_len);
}

McpToolLoader::~McpToolLoader() {
  retirePermanently();
}

std::string McpToolLoader::formatCatalogSummary(std::string_view description, size_t max_len) {
  const size_t cap = std::max<size_t>(4, max_len);
  size_t b = 0;
  while (b < description.size() && std::isspace(static_cast<unsigned char>(description[b])) != 0) {
    ++b;
  }
  size_t e = description.size();
  while (e > b && std::isspace(static_cast<unsigned char>(description[e - 1])) != 0) {
    --e;
  }
  std::string_view trimmed = description.substr(b, e - b);
  if (const size_t nl = trimmed.find_first_of("\r\n"); nl != std::string_view::npos) {
    trimmed = trimmed.substr(0, nl);
  }

  std::string collapsed;
  collapsed.reserve(trimmed.size());
  bool prev_space = true;
  for (unsigned char c : trimmed) {
    if (std::isspace(c) != 0) {
      if (!prev_space) {
        collapsed.push_back(' ');
        prev_space = true;
      }
    } else {
      collapsed.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
  if (collapsed.empty()) return {};

  if (utf::countCodePoints(collapsed) <= cap) {
    return collapsed;
  }
  return utf::capUtf8CodePoints(collapsed, cap - 3) + "...";
}

size_t McpToolLoader::publishGeneration(std::shared_ptr<proto::McpClient> client,
                                        const std::vector<proto::McpToolDef>& tools) {
  if (!client) {
    retireAll();
    return 0;
  }

  std::vector<std::shared_ptr<agent::ITool>> to_register;
  std::vector<std::string> to_unregister;
  size_t published_count = 0;

  {
    std::scoped_lock lk(reg_mu_);
    // 已永久退休的旧加载器拒绝任何延迟发布，防止覆盖或后续误删同名新实例已注册工具
    if (permanently_retired_) return 0;
    const uint64_t next_gen = ++next_generation_;

    std::unordered_map<std::string, OfferedEntry> next_offered;
    std::unordered_set<std::string> next_names;

    for (const auto& def : tools) {
      if (def.name.empty()) continue;
      const std::string qname = proto::McpClient::formatQualifiedToolName(server_name_, def.name);
      if (on_demand_ && (def.name == "load_tools" || qname == loader_tool_name_)) {
        continue;
      }
      if (!next_names.insert(qname).second) continue;

      auto adapter = std::make_shared<McpRemoteToolAdapter>(client, qname, def);
      if (on_demand_) {
        to_register.push_back(
            std::make_shared<OnDemandMcpTool>(state_, next_gen, qname, std::move(adapter)));
        next_offered.emplace(def.name, OfferedEntry{def.name, qname, def.description});
      } else {
        to_register.push_back(std::move(adapter));
      }
    }

    published_count = next_names.size();

    if (on_demand_) {
      {
        std::scoped_lock slk(state_->mu);
        state_->offered_by_raw = std::move(next_offered);
        state_->active_generation.store(published_count > 0 ? next_gen : 0,
                                        std::memory_order_release);
      }
      if (published_count > 0 && !loader_registered_) {
        to_register.push_back(std::make_shared<LoadToolsTool>(state_));
        loader_registered_ = true;
      } else if (published_count == 0 && loader_registered_) {
        to_unregister.push_back(loader_tool_name_);
        loader_registered_ = false;
      }
    } else {
      state_->active_generation.store(next_gen, std::memory_order_release);
    }

    for (const auto& old_name : registered_tool_names_) {
      if (!next_names.contains(old_name)) {
        to_unregister.push_back(old_name);
      }
    }
    registered_tool_names_ = std::move(next_names);

    // 在持有 reg_mu_ 期间串行同步外部叶子注册表 ToolRegistry，彻底消除并发 publish/retire 僵尸工具竞态
    if (registry_) {
      for (const auto& name : to_unregister) {
        registry_->unregisterTool(name);
      }
      for (auto& tool : to_register) {
        registry_->registerTool(std::move(tool));
      }
    }
  }
  return published_count;
}

void McpToolLoader::retireLocked() {
  {
    std::scoped_lock slk(state_->mu);
    state_->active_generation.store(0, std::memory_order_release);
    state_->offered_by_raw.clear();
  }
  if (registry_) {
    for (const auto& name : registered_tool_names_) {
      registry_->unregisterTool(name);
    }
    if (loader_registered_) {
      registry_->unregisterTool(loader_tool_name_);
    }
  }
  registered_tool_names_.clear();
  loader_registered_ = false;
}

void McpToolLoader::retireAll() {
  std::scoped_lock lk(reg_mu_);
  if (permanently_retired_) return;
  retireLocked();
}

void McpToolLoader::retirePermanently() {
  std::scoped_lock lk(reg_mu_);
  if (permanently_retired_) return;
  permanently_retired_ = true;
  retireLocked();
}

size_t McpToolLoader::toolCount() const noexcept {
  std::scoped_lock lk(reg_mu_);
  return registered_tool_names_.size();
}

std::string McpToolLoader::renderCatalog() const {
  if (!on_demand_) return {};
  std::unordered_map<std::string, std::string> snap;
  {
    std::scoped_lock lk(state_->mu);
    if (state_->active_generation.load(std::memory_order_acquire) == 0) return {};
    for (const auto& [raw, entry] : state_->offered_by_raw) {
      snap.emplace(raw, entry.description);
    }
  }
  return renderCatalogFromState(state_->server_name, state_->loader_tool_name,
                                state_->catalog_desc_max_len, snap);
}

namespace {

// 内置 MCP Resources 聚合工具（提供资源列表、URI 模板列表与资源读取）
class McpResourceOpTool final : public agent::ITool {
public:
  McpResourceOpTool(ConnectedMcpClientsFn clients_fn, int mode)
      : clients_fn_(std::move(clients_fn)), mode_(mode) {}

  llm::ToolSchema schema() const override {
    if (mode_ == 0) {
      return {"list_mcp_resources", "List resources exposed by connected MCP servers.",
              {{"type", "object"}, {"properties", {{"server", {{"type", "string"}}}}}}};
    }
    if (mode_ == 1) {
      return {"list_mcp_resource_templates",
              "List resource URI templates exposed by connected MCP servers.",
              {{"type", "object"}, {"properties", {{"server", {{"type", "string"}}}}}}};
    }
    return {"read_mcp_resource", "Read a resource by URI from a connected MCP server.",
            {{"type", "object"},
             {"properties", {{"server", {{"type", "string"}}}, {"uri", {{"type", "string"}}}}},
             {"required", nlohmann::json::array({"server", "uri"})}}};
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return 75'000; }

  agent::ToolResult execute(const nlohmann::json& args,
                            const agent::ToolExecutionContext& ctx) override {
    if (!clients_fn_) return {"MCP manager unavailable", true};
    const std::string srv = args.value("server", std::string{});
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : clients_fn_()) {
      if (!c || (!srv.empty() && c->serverName() != srv)) continue;
      if (mode_ == 0) {
        if (auto r = c->listResources(ctx.stop); r) {
          for (const auto& d : r.value()) {
            arr.push_back({{"server", c->serverName()},
                           {"uri", d.uri},
                           {"name", d.name},
                           {"mimeType", d.mime_type}});
          }
        }
      } else if (mode_ == 1) {
        if (auto r = c->listResourceTemplates(ctx.stop); r) {
          for (const auto& d : r.value()) {
            arr.push_back({{"server", c->serverName()},
                           {"uriTemplate", d.uri_template},
                           {"name", d.name},
                           {"description", d.description}});
          }
        }
      } else {
        auto r = c->readResource(args.value("uri", std::string{}), ctx.stop);
        return r ? agent::ToolResult{r.value(), false}
                 : agent::ToolResult{r.error().message, true};
      }
    }
    return (mode_ == 2) ? agent::ToolResult{"MCP server not found: " + srv, true}
                        : agent::ToolResult{arr.dump(2), false};
  }

private:
  ConnectedMcpClientsFn clients_fn_;
  int mode_ = 0;
};

}  // namespace

std::vector<std::shared_ptr<agent::ITool>> createMcpResourceTools(ConnectedMcpClientsFn clients_fn) {
  return {
      std::make_shared<McpResourceOpTool>(clients_fn, 0),
      std::make_shared<McpResourceOpTool>(clients_fn, 1),
      std::make_shared<McpResourceOpTool>(std::move(clients_fn), 2),
  };
}

}  // namespace dsh::plugin
