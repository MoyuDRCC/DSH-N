#include "crash_guard.h"

#include "compat/paths.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <dbghelp.h>
#endif

namespace dsh::app {

namespace {

std::atomic<CrashCleanupFn> g_cleanup_hook{nullptr};
std::atomic<CrashRecoveryFn> g_recovery_hook{nullptr};
std::atomic<bool> g_handling{false};
// 可读报告头的 locale 标识（指向静态字面量；主进程在语言确定前后各更新一次）。
std::atomic<const char*> g_locale{"en"};

#ifdef _WIN32
using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                          PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION,
                                          PMINIDUMP_CALLBACK_INFORMATION);

// 与 crash_report.cpp 一致支持长路径：目录以 \\?\ 前缀保存，容量取 Win32 长路径上限。
constexpr size_t kDumpDirCapacity = 32768;
wchar_t g_dump_dir[kDumpDirCapacity]{};
// 最近一次写出的可读崩溃报告路径（恢复面板文案引用；崩溃态下只由崩溃线程写一次）。
wchar_t g_report_path[kDumpDirCapacity + 96]{};
std::atomic<MiniDumpWriteDumpFn> g_write_dump_fn{nullptr};
std::atomic<bool> g_running{false};

// 原生崩溃或 std::terminate 的可读报告：固定栈缓冲 + Win32 直接落盘，不分配堆、不加锁，先于 minidump 写出。
// message 为空时写“未处理异常”的异常码与地址；非空时写调用方给的说明（std::terminate）。
void writeReadableCrashReport(EXCEPTION_POINTERS* ex_info, const char* message = nullptr) {
  if (g_dump_dir[0] == L'\0') return;
  SYSTEMTIME utc{};
  GetSystemTime(&utc);
  // 仅在 g_handling 保护下单线程调用：大容量路径缓冲放静态区，避免占用崩溃线程的栈。
  wchar_t* path = g_report_path;
  path[0] = L'\0';
  const int path_len = std::swprintf(path, static_cast<size_t>(kDumpDirCapacity + 96),
                                     L"%ls\\crash-%04u-%02u-%02uT%02u-%02u-%02u-%03uZ-main.log", g_dump_dir,
                                     utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond,
                                     utc.wMilliseconds);
  if (path_len <= 0) return;
  HANDLE hf = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hf == INVALID_HANDLE_VALUE) {
    path[0] = L'\0';  // 报告没写成：不要把候选路径当成已写出的报告给恢复界面
    return;
  }
  const unsigned long code = (ex_info && ex_info->ExceptionRecord) ? ex_info->ExceptionRecord->ExceptionCode : 0u;
  const void* address = (ex_info && ex_info->ExceptionRecord) ? ex_info->ExceptionRecord->ExceptionAddress : nullptr;
#if defined(_M_ARM64)
  constexpr const char* kArch = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
  constexpr const char* kArch = "x64";
#else
  constexpr const char* kArch = "x86";
#endif
  char error_line[640]{};
  if (message) {
    std::snprintf(error_line, sizeof(error_line), "%s\n", message);
  } else {
    std::snprintf(error_line, sizeof(error_line), "Unhandled exception 0x%08lX at address %p\n", code, address);
  }
  char report[2048]{};
  const int len = std::snprintf(
      report, sizeof(report),
      "time: %04u-%02u-%02uT%02u:%02u:%02u.%03uZ\n"
      "source: main\n"
      "phase: %s\n"
      "app: DeepSeek Harness " DSH_APP_VERSION "\n"
      "platform: win32 %s\n"
      "runtime: native (elcpp)\n"
      "locale: %s\n"
      "shell pid: %lu\n"
      "\n--- error ---\n"
      "%s"
      "\n--- renderer console (error level, oldest first) ---\n"
      "(no error-level renderer console output was captured)\n",
      utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond, utc.wMilliseconds,
      g_running.load(std::memory_order_relaxed) ? "running" : "startup", kArch,
      g_locale.load(std::memory_order_relaxed), static_cast<unsigned long>(GetCurrentProcessId()), error_line);
  if (len > 0) {
    DWORD written = 0;
    WriteFile(hf, report, static_cast<DWORD>(std::min<int>(len, static_cast<int>(sizeof(report) - 1))), &written, nullptr);
  }
  CloseHandle(hf);
}

void pruneOldDumpsOnStartup(const std::filesystem::path& dir, size_t max_keep) {
  std::error_code ec;
  std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> dumps;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec) || entry.path().extension() != L".dmp") continue;
    const auto wt = entry.last_write_time(ec);
    if (!ec) dumps.emplace_back(wt, entry.path());
  }
  if (dumps.size() <= max_keep) return;
  std::sort(dumps.begin(), dumps.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  for (size_t i = max_keep; i < dumps.size(); ++i) {
    std::filesystem::remove(dumps[i].second, ec);
  }
}

void runCleanupHookSafe(CrashCleanupFn fn) {
  if (!fn) return;
  __try {
    fn();
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// 恢复面板可能分配/建窗：用 SEH 兜住面板自身的异常，失败就照旧终止进程。
void runRecoveryHookSafe(const char* message) {
  auto fn = g_recovery_hook.load(std::memory_order_acquire);
  if (!fn) return;
  __try {
    fn(message, g_report_path);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

// 崩溃态严禁加锁、堆分配或 LoadLibrary：使用预加载函数指针与静态缓冲直接落盘 .dmp。
void writeNativeMinidump(EXCEPTION_POINTERS* ex_info) {
  auto write_fn = g_write_dump_fn.load(std::memory_order_acquire);
  if (!write_fn || g_dump_dir[0] == L'\0') return;
  SYSTEMTIME st{};
  GetLocalTime(&st);
  static wchar_t dump_path[kDumpDirCapacity + 96]{};
  const int n = std::swprintf(dump_path, std::size(dump_path),
                              L"%ls\\dsh_desktop_%04u%02u%02u_%02u%02u%02u_%lu.dmp",
                              g_dump_dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                              static_cast<unsigned long>(GetCurrentProcessId()));
  if (n <= 0) return;
  HANDLE hf = CreateFileW(dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hf == INVALID_HANDLE_VALUE) return;
  MINIDUMP_EXCEPTION_INFORMATION mei{};
  mei.ThreadId = GetCurrentThreadId();
  mei.ExceptionPointers = ex_info;
  mei.ClientPointers = FALSE;
  const auto dump_type = static_cast<MINIDUMP_TYPE>(
      MiniDumpNormal | MiniDumpWithIndirectlyReferencedMemory | MiniDumpScanMemory);
  write_fn(GetCurrentProcess(), GetCurrentProcessId(), hf, dump_type,
           ex_info ? &mei : nullptr, nullptr, nullptr);
  CloseHandle(hf);
}

// std::terminate（后台线程未捕获的 C++ 异常等）不会经过 SEH 过滤器：同样先落可读报告与转储，再终止。
void terminateCrashHandler() {
  char message[512]{};
  std::snprintf(message, sizeof(message), "std::terminate called");
  if (auto current = std::current_exception()) {
    try {
      std::rethrow_exception(current);
    } catch (const std::exception& failure) {
      std::snprintf(message, sizeof(message), "std::terminate: %s", failure.what());
    } catch (...) {
      std::snprintf(message, sizeof(message), "std::terminate: unknown exception");
    }
  }
  if (!g_handling.exchange(true, std::memory_order_acq_rel)) {
    writeReadableCrashReport(nullptr, message);
    writeNativeMinidump(nullptr);
    runCleanupHookSafe(g_cleanup_hook.load(std::memory_order_acquire));
    runRecoveryHookSafe(message);
  }
  std::abort();
}

LONG WINAPI unhandledCrashFilter(EXCEPTION_POINTERS* ex_info) {
  // 防止异常回调重入死循环
  if (g_handling.exchange(true, std::memory_order_acq_rel)) {
    return EXCEPTION_EXECUTE_HANDLER;
  }

  // 先落一份可读文本报告（固定缓冲），再走预加载函数指针写 minidump。
  writeReadableCrashReport(ex_info);

  writeNativeMinidump(ex_info);

  // 转储落盘后再以 SEH 保护执行无锁紧急清理（避免清理异常破坏转储）
  runCleanupHookSafe(g_cleanup_hook.load(std::memory_order_acquire));
  char recovery_message[128]{};
  const unsigned long ex_code = (ex_info && ex_info->ExceptionRecord) ? ex_info->ExceptionRecord->ExceptionCode : 0u;
  const void* ex_address = (ex_info && ex_info->ExceptionRecord) ? ex_info->ExceptionRecord->ExceptionAddress : nullptr;
  std::snprintf(recovery_message, sizeof(recovery_message), "Unhandled exception 0x%08lX at address %p", ex_code, ex_address);
  runRecoveryHookSafe(recovery_message);
  return EXCEPTION_EXECUTE_HANDLER;
}
#endif

}  // namespace

void installCrashGuard(const std::filesystem::path& dump_dir, size_t max_retained) {
#ifdef _WIN32
  std::error_code ec;
  const std::filesystem::path native_dump_dir = dsh::compat::toNativeLongPath(dump_dir);
  std::filesystem::create_directories(native_dump_dir, ec);
  pruneOldDumpsOnStartup(native_dump_dir, std::max<size_t>(1, max_retained));

  // 保存 \\?\ 前缀的原生路径：SEH 过滤器里直接用 CreateFileW 写长路径，不再受 MAX_PATH 限制。
  const std::wstring ws = native_dump_dir.wstring();
  if (!ws.empty() && ws.size() + 1 < std::size(g_dump_dir)) {
    std::wmemcpy(g_dump_dir, ws.c_str(), ws.size() + 1u);
  }
  if (!g_write_dump_fn.load(std::memory_order_acquire)) {
    if (HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll")) {
      g_write_dump_fn.store(
          reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump")),
          std::memory_order_release);
    }
  }
  SetUnhandledExceptionFilter(&unhandledCrashFilter);
  std::set_terminate(&terminateCrashHandler);
#else
  (void)dump_dir;
  (void)max_retained;
#endif
}

void setCrashCleanupHook(CrashCleanupFn hook) noexcept {
  g_cleanup_hook.store(hook, std::memory_order_release);
}

void setCrashRecoveryHook(CrashRecoveryFn hook) noexcept {
  g_recovery_hook.store(hook, std::memory_order_release);
}

void setCrashGuardRunning(bool running) noexcept {
  g_running.store(running, std::memory_order_relaxed);
}

void setCrashGuardLocale(const char* locale) noexcept {
  if (locale != nullptr && locale[0] != '\0') g_locale.store(locale, std::memory_order_release);
}

}  // namespace dsh::app
