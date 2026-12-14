#include "crash_guard.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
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
std::atomic<bool> g_handling{false};

#ifdef _WIN32
using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                          PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION,
                                          PMINIDUMP_CALLBACK_INFORMATION);

wchar_t g_dump_dir[MAX_PATH]{};
std::atomic<MiniDumpWriteDumpFn> g_write_dump_fn{nullptr};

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

LONG WINAPI unhandledCrashFilter(EXCEPTION_POINTERS* ex_info) {
  // 防止异常回调重入死循环
  if (g_handling.exchange(true, std::memory_order_acq_rel)) {
    return EXCEPTION_EXECUTE_HANDLER;
  }

  // 崩溃态严禁加锁、堆分配或 LoadLibrary：优先使用预加载函数指针与静态缓冲直接落盘 .dmp
  if (auto write_fn = g_write_dump_fn.load(std::memory_order_acquire); write_fn && g_dump_dir[0] != L'\0') {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t dump_path[MAX_PATH + 96]{};
    const int n = std::swprintf(dump_path, std::size(dump_path),
                                L"%ls\\dsh_desktop_%04u%02u%02u_%02u%02u%02u_%lu.dmp",
                                g_dump_dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                                static_cast<unsigned long>(GetCurrentProcessId()));
    if (n > 0) {
      HANDLE hf = CreateFileW(dump_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (hf != INVALID_HANDLE_VALUE) {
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
    }
  }

  // 转储落盘后再以 SEH 保护执行无锁紧急清理（避免清理异常破坏转储）
  runCleanupHookSafe(g_cleanup_hook.load(std::memory_order_acquire));
  return EXCEPTION_EXECUTE_HANDLER;
}
#endif

}  // namespace

void installCrashGuard(const std::filesystem::path& dump_dir, size_t max_retained) {
#ifdef _WIN32
  std::error_code ec;
  std::filesystem::create_directories(dump_dir, ec);
  pruneOldDumpsOnStartup(dump_dir, std::max<size_t>(1, max_retained));

  const std::wstring ws = dump_dir.wstring();
  if (!ws.empty() && ws.size() < MAX_PATH) {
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
#else
  (void)dump_dir;
  (void)max_retained;
#endif
}

void setCrashCleanupHook(CrashCleanupFn hook) noexcept {
  g_cleanup_hook.store(hook, std::memory_order_release);
}

}  // namespace dsh::app
