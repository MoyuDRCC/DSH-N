#include "proto/mcp_probe.h"

#include "proto/mcp_client.h"

#include <algorithm>
#include <chrono>

namespace dsh::proto {

namespace {

constexpr int kProbeMaxPages = 16;
constexpr size_t kProbeMaxToolNames = 512;

int64_t elapsedMs(std::chrono::steady_clock::time_point started) noexcept {
  const auto diff = std::chrono::steady_clock::now() - started;
  return std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(diff).count());
}

void populateFailure(McpProbeResult& out,
                     const McpClient& client,
                     const Error& err,
                     std::stop_token stop,
                     std::chrono::steady_clock::time_point started) {
  out.ok = false;
  out.duration_ms = elapsedMs(started);
  out.auth_reason = client.lastAuthReason();
  out.missing_credentials =
      (err.domain == ErrorDomain::Credential && err.code == "MISSING_CREDENTIAL");
  if (stop.stop_requested() || err.domain == ErrorDomain::Cancelled) {
    out.error = "probe aborted";
  } else {
    out.error = err.message;
  }
}

}  // namespace

McpProbeResult probeMcpServer(
    const compat::McpServerConfig& cfg,
    std::shared_ptr<net::IHttpTransport> http,
    std::shared_ptr<compat::CredentialStore> creds,
    std::stop_token stop,
    int64_t timeout_ms) {
  const auto started = std::chrono::steady_clock::now();
  const int64_t budget_ms = std::clamp<int64_t>(timeout_ms > 0 ? timeout_ms : 10'000, 500, 120'000);
  const auto deadline = started + std::chrono::milliseconds(budget_ms);

  McpProbeResult out;
  out.stage = "connect";

  if (stop.stop_requested()) {
    out.duration_ms = elapsedMs(started);
    out.error = "probe aborted";
    return out;
  }

  // 允许对 disabled=true 的服务器草稿/配置执行独立隔离探活
  compat::McpServerConfig probe_cfg = cfg;
  probe_cfg.disabled = false;

  auto client = std::make_shared<McpClient>(std::move(probe_cfg), std::move(http), std::move(creds));
  client->setOperationDeadline(deadline);

  // 确保任何返回路径均安全回收临时连接与子进程
  struct CloseGuard {
    std::shared_ptr<McpClient> cli;
    std::stop_token st;
    ~CloseGuard() {
      if (cli) cli->close(/*skip_http_delete=*/false, st);
    }
  } close_guard{client, stop};

  // 阶段 1：握手连接（OAuth 过期可刷新令牌会顺带被动刷新落盘，绝不弹浏览器）
  auto init_res = client->initialize(stop);
  if (!init_res) {
    populateFailure(out, *client, init_res.error(), stop, started);
    return out;
  }

  // 阶段 2：分页拉取工具名列表（最多 16 页、最多 512 个工具名、共享总时间预算）
  out.stage = "list";
  if (!client->serverAdvertisedNoTools()) {
    std::string cursor;
    for (int page = 0; page < kProbeMaxPages; ++page) {
      if (stop.stop_requested()) {
        out.ok = false;
        out.duration_ms = elapsedMs(started);
        out.error = "probe aborted";
        return out;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        out.ok = false;
        out.duration_ms = elapsedMs(started);
        out.error = "MCP probe timed out during tool listing";
        return out;
      }

      auto page_res = client->listToolsPage(cursor, stop);
      if (!page_res) {
        populateFailure(out, *client, page_res.error(), stop, started);
        return out;
      }

      for (auto& tool : page_res.value().tools) {
        if (out.tool_names.size() >= kProbeMaxToolNames) {
          out.truncated = true;
          break;
        }
        out.tool_names.push_back(std::move(tool.name));
      }
      if (out.truncated) break;

      cursor = std::move(page_res.value().next_cursor);
      if (cursor.empty()) break;
      if (page == kProbeMaxPages - 1) {
        out.truncated = true;
      }
    }
  }

  out.ok = true;
  out.duration_ms = elapsedMs(started);
  return out;
}

}  // namespace dsh::proto
