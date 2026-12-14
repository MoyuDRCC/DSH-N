#pragma once

#include "account/deepseek_account.h"
#include "base/result.h"
#include "net/http_transport.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>

namespace dsh::account {

enum class ChatExportStage : uint8_t {
  Requesting = 0,
  Waiting = 1,
  Downloading = 2,
};

struct ChatExportRequestOptions {
  std::filesystem::path staging_dir;
  std::string ui_locale = "zh-CN";
  int64_t poll_interval_ms = 2500;
  int64_t wait_timeout_ms = 10 * 60 * 1000;
  uint64_t max_bytes = 5ULL * 1024ULL * 1024ULL * 1024ULL;  // 对齐原版 5 GiB 上限
  std::function<void(ChatExportStage)> on_stage;
  std::function<void(uint64_t received, int64_t total_or_neg1)> on_download_progress;
};

struct DownloadedChatExport {
  std::filesystem::path staged_zip_path;
  int64_t exported_at_ms = 0;
  bool reused_existing = false;
};

// 对齐原版 @deepseek-ai/dsh-deepseek-account/chat-history.ts 与 deepseek-chat-import/account-export.ts：
// - 请求 GET /api/v0/chat_history/export 与轮询 GET /api/v0/chat_history/download；
// - 绑定启动时的已登录账号令牌，若期间登出或切换账号立即以 SIGNED_OUT 中止；
// - 对签名下载链接校验 https 且不附带任何账号鉴权头，流式落盘至 staging_dir。
Result<DownloadedChatExport> downloadDeepSeekAccountChatExport(
    DeepSeekAccountService& account,
    const std::shared_ptr<net::IHttpTransport>& transport,
    const ChatExportRequestOptions& opts,
    std::stop_token stop);

}  // namespace dsh::account
