#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::app {

// 致命失败出现的位置（对齐原版 apps/desktop/src/crash-report.ts 的 CrashReportSource）。
enum class CrashReportSource : uint8_t { Host, WebBoot, Renderer, Main };

// 致命失败发生时后端是否已经就绪（对齐原版 CrashReportPhase）。
enum class CrashReportPhase : uint8_t { Startup, Running };

// 每份报告头部记录的应用与运行环境事实。
struct CrashReportApp {
  std::string name = "DeepSeek Harness";
  std::string version;
  std::string platform;
  std::string arch;
  std::string runtime;                 // 原生外壳运行时标识（原版对应 electron/node 两行）
  std::string locale;
};

// 一次致命失败的完整诊断输入；error/host_diagnostic/console 在渲染前统一脱敏。
struct CrashReportInput {
  CrashReportSource source = CrashReportSource::Main;
  CrashReportPhase phase = CrashReportPhase::Startup;
  std::string error;
  std::string host_diagnostic;         // 非空时写入独立的 host diagnostic 段
  std::vector<std::string> renderer_console;  // 最近 error 级输出，旧→新
  CrashReportApp app;
  int64_t time_unix_ms = 0;
};

// 原版保留份数、错误正文上限（字节）与渲染输出上限（字节）。
inline constexpr size_t kCrashReportsRetained = 10;
inline constexpr size_t kCrashReportErrorSectionMaxBytes = 256 * 1024;
inline constexpr size_t kCrashReportConsoleMaxBytes = 64 * 1024;

std::string crashReportSourceName(CrashReportSource source);
std::string crashReportPhaseName(CrashReportPhase phase);

// 与 crashReportFileName(time, source) 相同：crash-<UTC，: 与 . 换成 ->-<source>.log。
std::string crashReportFileName(int64_t time_unix_ms, CrashReportSource source);

std::string renderCrashReport(const CrashReportInput& input);

// 写入 <directory>/crash-<UTC>-<source>.log（独占创建，不覆盖同名旧报告）；失败返回空路径。
std::wstring writeCrashReport(const std::filesystem::path& directory, const CrashReportInput& input);

// 只清理严格匹配原版命名规则的旧报告，保留最新 retained 份；不触碰目录里的其它文件。
void pruneCrashReports(const std::filesystem::path& directory, size_t retained = kCrashReportsRetained);

// 当前 UTC 时间的 Unix 毫秒数。
int64_t nowUnixMs();

}  // namespace dsh::app
