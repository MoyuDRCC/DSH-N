#pragma once

#include "crash_report.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace dsh::app {

// 一次致命失败恢复所需的进程事实。
struct FatalRecoveryOptions {
  std::filesystem::path dsh_home;
  std::string app_version;
  std::string language;           // 最后确认的界面语言；空或非法时回退系统语言（同原版）
  std::wstring command_line;      // 原样重启当前进程的命令行
  std::wstring working_directory; // 进程最初的工作目录（重启时作为 lpCurrentDirectory 显式传入）
  CrashReportPhase phase = CrashReportPhase::Startup;
};

// 原版 resolveDesktopLocale 解析出的报告 locale 标识（"en"、"zh-CN" 等，静态存储）；
// fatal_recovery 的书面报告与 crash_guard 的原生崩溃报告共用，保证两处报告头一致。
const char* recoveryLocaleId(std::string_view language);

// 对应 rc.4 DesktopFatalRecovery：先写可读崩溃报告，再显示恢复面板并执行选择。
// 同一进程只处理首次致命失败；返回进程退出码（退出/重启/禁用插件后重启均为 0）。
int runFatalRecovery(const FatalRecoveryOptions& options, const std::string& error);

// 原生崩溃（SEH / std::terminate，不展开栈）后的恢复：崩溃线程里不建 elcpp 窗口、不跑消息循环，
// 改用系统消息框（是=重启、否=禁用第三方插件后重启、取消=退出），报告路径来自 crash_guard。
int runNativeFatalRecovery(const FatalRecoveryOptions& options, const std::string& error, const std::wstring& report_path);

}  // namespace dsh::app
