#pragma once

#include "compat/credentials.h"
#include "crash_report.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::app {

// 一次致命失败恢复所需的进程事实。
struct FatalRecoveryOptions {
  std::filesystem::path dsh_home;
  std::string app_version;
  std::string language;           // 最后确认的界面语言；空或非法时回退系统语言
  std::wstring command_line;      // 原样重启当前进程的命令行
  std::wstring working_directory; // 进程最初的工作目录（重启时作为 lpCurrentDirectory 显式传入）
  CrashReportPhase phase = CrashReportPhase::Startup;
  // 启动时因凭据文档被拒绝而失败时携带（路径与不含原文的分类原因）。
  std::optional<dsh::compat::CredentialsDocumentFailure> credentials_failure;
};

// 报告使用的 locale 标识（"en"、"zh-CN" 等，静态存储）；
// fatal_recovery 的书面报告与 crash_guard 的原生崩溃报告共用，保证两处报告头一致。
const char* recoveryLocaleId(std::string_view language);

// 致命恢复流程：先写可读崩溃报告，再显示恢复面板并执行选择。
// 同一进程只处理首次致命失败；返回进程退出码（退出/重启/禁用插件后重启均为 0）。
int runFatalRecovery(const FatalRecoveryOptions& options, const std::string& error);

}  // namespace dsh::app
