#pragma once

#include "plugin/services/session_ext_services.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <vector>

namespace dsh::ui {

// DeepSeek 官网对话导入弹窗共享运行态（支持账号一键导出 + 本地 ZIP64/JSON 文件双源与真实取消令牌）
struct ChatImportModalState {
  enum class SourceTab : uint8_t { Account = 0, File = 1 };

  std::mutex mu;
  bool open = false;
  bool running = false;
  bool has_summary = false;
  SourceTab tab = SourceTab::Account;
  plugin::ChatImportAccountPhase phase = plugin::ChatImportAccountPhase::Requesting;
  uint64_t dl_received = 0;
  int64_t dl_total = -1;
  std::wstring file_path;
  std::wstring target_ws;
  std::wstring error;
  int done = 0;
  int total = 0;
  int imported_count = 0;
  int omitted_count = 0;
  int skipped_count = 0;
  bool reused_account_export = false;
  std::string first_session_id;
  std::vector<el::ui::SelectOption> ws_options;
  std::shared_ptr<std::stop_source> cancel_src;
};

void openChatImportModalState(const std::shared_ptr<ChatImportModalState>& st,
                              const std::wstring& default_ws,
                              bool account_signed_in);
void closeChatImportModalState(const std::shared_ptr<ChatImportModalState>& st);
bool isChatImportModalStateOpen(const std::shared_ptr<ChatImportModalState>& st) noexcept;

void renderChatImportModalDialog(const std::shared_ptr<ChatImportModalState>& st,
                                 const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal);

}  // namespace dsh::ui
