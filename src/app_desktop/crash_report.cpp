#include "crash_report.h"

#include "base/log.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <system_error>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <process.h>
#else
#  include <unistd.h>
#endif

namespace dsh::app {

namespace {

struct UtcParts {
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  int millis = 0;
};

UtcParts utcParts(int64_t time_unix_ms) {
  const int64_t seconds = time_unix_ms / 1000;
  int millis = static_cast<int>(time_unix_ms % 1000);
  if (millis < 0) millis += 1000;
  const std::time_t t = static_cast<std::time_t>(seconds);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  return {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, millis};
}

// 报告正文的 UTC ISO 时间与文件名时间共用同一组字段；文件名把 : 与 . 换成 -（原版 crashReportFileName）。
std::string formatUtc(int64_t time_unix_ms, bool for_file_name) {
  const UtcParts p = utcParts(time_unix_ms);
  char buf[48];
  if (for_file_name) {
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d-%02d-%02d-%03dZ", p.year, p.month, p.day, p.hour,
                  p.minute, p.second, p.millis);
  } else {
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", p.year, p.month, p.day, p.hour,
                  p.minute, p.second, p.millis);
  }
  return buf;
}

long currentProcessId() {
#if defined(_WIN32)
  return static_cast<long>(_getpid());
#else
  return static_cast<long>(getpid());
#endif
}

// 与 CRASH_REPORT_NAME 等价：crash-<YYYY-MM-DDTHH-MM-SS-mmmZ>-<host|web-boot|renderer|main>.log。
bool isCrashReportName(std::string_view name) {
  constexpr std::string_view kPrefix = "crash-";
  constexpr std::string_view kSuffix = ".log";
  constexpr size_t kStampLen = 24;  // YYYY-MM-DDTHH-MM-SS-mmmZ
  constexpr size_t kSourcePos = kPrefix.size() + kStampLen + 1;
  if (name.size() <= kSourcePos + kSuffix.size()) return false;
  if (!name.starts_with(kPrefix) || !name.ends_with(kSuffix)) return false;
  const std::string_view stamp = name.substr(kPrefix.size(), kStampLen);
  for (size_t i = 0; i < stamp.size(); ++i) {
    const bool digit = stamp[i] >= '0' && stamp[i] <= '9';
    const bool separator = (i == 4 || i == 7) ? stamp[i] == '-'
                        : (i == 10) ? stamp[i] == 'T'
                        : (i == 13 || i == 16) ? stamp[i] == '-'
                        : (i == 19) ? stamp[i] == '-'
                        : (i == 23) ? stamp[i] == 'Z' : false;
    if (!digit && !separator) return false;
  }
  if (name[kPrefix.size() + kStampLen] != '-') return false;
  const std::string_view source = name.substr(kSourcePos, name.size() - kSourcePos - kSuffix.size());
  return source == "host" || source == "web-boot" || source == "renderer" || source == "main";
}

// 只保留最近字节上限内的渲染输出：从最新一行向前累计，单行超限也整行保留（原版 RendererConsoleTail）。
std::string boundedConsole(const std::vector<std::string>& lines) {
  if (lines.empty()) return "(no error-level renderer console output was captured)";
  size_t first = lines.size();
  size_t bytes = 0;
  while (first > 0) {
    const size_t line_bytes = lines[first - 1].size() + (first - 1 == lines.size() - 1 ? 0 : 1);
    if (first < lines.size() && bytes + line_bytes > kCrashReportConsoleMaxBytes) break;
    bytes += line_bytes;
    --first;
  }
  std::string out;
  for (size_t i = first; i < lines.size(); ++i) {
    if (i != first) out.push_back('\n');
    out += dsh::log::redactSecrets(lines[i]);
  }
  return out;
}

}  // namespace

std::string crashReportSourceName(CrashReportSource source) {
  switch (source) {
    case CrashReportSource::Host: return "host";
    case CrashReportSource::WebBoot: return "web-boot";
    case CrashReportSource::Renderer: return "renderer";
    case CrashReportSource::Main: return "main";
  }
  return "main";
}

std::string crashReportPhaseName(CrashReportPhase phase) {
  return phase == CrashReportPhase::Running ? "running" : "startup";
}

std::string crashReportFileName(int64_t time_unix_ms, CrashReportSource source) {
  return "crash-" + formatUtc(time_unix_ms, true) + "-" + crashReportSourceName(source) + ".log";
}

int64_t nowUnixMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string renderCrashReport(const CrashReportInput& input) {
  const CrashReportApp& app = input.app;
  std::string header;
  header += "time: " + formatUtc(input.time_unix_ms, false) + "\n";
  header += "source: " + crashReportSourceName(input.source) + "\n";
  header += "phase: " + crashReportPhaseName(input.phase) + "\n";
  header += "app: " + app.name + " " + app.version + "\n";
  header += "platform: " + app.platform + " " + app.arch + "\n";
  header += "runtime: " + app.runtime + "\n";
  header += "locale: " + app.locale + "\n";
  header += "shell pid: " + std::to_string(currentProcessId());

  // 报告会作为工单附件流转：错误正文、Host 诊断与渲染输出都必须先脱敏再落盘。
  std::string error = dsh::log::redactSecrets(input.error);
  if (error.size() > kCrashReportErrorSectionMaxBytes) {
    error.resize(kCrashReportErrorSectionMaxBytes);
    error += "\n… (error section cut at " + std::to_string(kCrashReportErrorSectionMaxBytes) + " characters)";
  }

  std::string out = header + "\n\n--- error ---\n" + error + "\n\n";
  if (!input.host_diagnostic.empty()) {
    out += "--- host diagnostic (as reported by the Host process) ---\n";
    out += dsh::log::redactSecrets(input.host_diagnostic);
    out += "\n\n";
  }
  out += "--- renderer console (error level, oldest first) ---\n";
  out += boundedConsole(input.renderer_console);
  out += "\n";
  return out;
}

std::wstring writeCrashReport(const std::filesystem::path& directory, const CrashReportInput& input) {
  std::error_code ec;
  std::filesystem::create_directories(dsh::compat::toNativeLongPath(directory), ec);
  const std::filesystem::path path = directory / dsh::utf::utf8ToWide(crashReportFileName(input.time_unix_ms, input.source));
  // 长路径（>MAX_PATH）的 DSH_HOME 也要能落报告：Win32 调用一律使用 \\?\ 前缀的原生路径，返回值仍是普通显示路径。
  const std::filesystem::path native_path = dsh::compat::toNativeLongPath(path);
  const std::string text = renderCrashReport(input);
#if defined(_WIN32)
  // 独占创建（CREATE_NEW）：同名报告已存在时不覆盖也不截断旧诊断。
  HANDLE handle = CreateFileW(native_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    dsh::log::error("desktop", "crash report could not be written: " + dsh::utf::wideToUtf8(path.wstring()));
    return {};
  }
  size_t offset = 0;
  bool ok = true;
  while (offset < text.size()) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - offset, 1u << 20));
    if (!WriteFile(handle, text.data() + offset, chunk, &written, nullptr) || written == 0) { ok = false; break; }
    offset += written;
  }
  CloseHandle(handle);
  if (!ok) { std::filesystem::remove(native_path, ec); return {}; }
  return path.wstring();
#else
  std::ofstream out(native_path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    dsh::log::error("desktop", "crash report could not be written: " + dsh::utf::wideToUtf8(path.wstring()));
    return {};
  }
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  out.close();
  if (!out) return {};
  return path.wstring();
#endif
}

void pruneCrashReports(const std::filesystem::path& directory, size_t retained) {
  std::error_code ec;
  const std::filesystem::path native_directory = dsh::compat::toNativeLongPath(directory);
  if (!std::filesystem::is_directory(native_directory, ec) || ec) return;  // 目录不存在不是故障
  std::vector<std::string> reports;
  for (const auto& entry : std::filesystem::directory_iterator(native_directory, ec)) {
    if (ec) break;
    std::error_code entry_ec;
    if (!entry.is_regular_file(entry_ec) || entry_ec) continue;
    const std::string name = dsh::utf::wideToUtf8(entry.path().filename().wstring());
    if (isCrashReportName(name)) reports.push_back(name);
  }
  if (reports.size() <= retained) return;
  std::sort(reports.begin(), reports.end());
  const size_t excess = reports.size() - retained;
  for (size_t i = 0; i < excess; ++i) {
    std::error_code remove_ec;
    std::filesystem::remove(dsh::compat::toNativeLongPath(directory / dsh::utf::utf8ToWide(reports[i])), remove_ec);
    if (remove_ec) {
      dsh::log::error("desktop", "stale crash report could not be removed: " + reports[i]);
    }
  }
}

}  // namespace dsh::app
