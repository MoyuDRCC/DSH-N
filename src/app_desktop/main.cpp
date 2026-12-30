#include "base/log.h"
#include "base/utf.h"
#include "compat/credentials.h"
#include "compat/paths.h"
#include "crash_guard.h"
#include "crash_report.h"
#include "el/ui.h"
#include "fatal_recovery.h"
#ifdef EL_ENABLE_INSPECTOR
#include "el/devtools/inspector.h"
#endif
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/shell/shell_views.h"
#include "update/update_installer.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#  include <psapi.h>
#else
#  include <csignal>
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace {

#if defined(_WIN32)
double processCpuTimeMs() {
  FILETIME create_t{}, exit_t{}, kernel_t{}, user_t{};
  if (!GetProcessTimes(GetCurrentProcess(), &create_t, &exit_t, &kernel_t, &user_t)) return 0.0;
  auto to100ns = [](const FILETIME& ft) -> uint64_t {
    return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
  };
  return static_cast<double>(to100ns(kernel_t) + to100ns(user_t)) / 10'000.0;
}

// 初始窗口按主显示器工作区的 DIP 上限取值：高 DPI 下固定 1440x900 会超出工作区被裁剪；
// 直接截到可用工作区的 90%，让面板按设计走浮层而不是硬挤 dock。
el::Size resolveInitialWindowSize() {
  RECT work{0, 0, 1440, 900};
  HMONITOR monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO info{sizeof(info)};
  if (monitor != nullptr && GetMonitorInfoW(monitor, &info)) work = info.rcWork;
  UINT dpi = 96;
  if (HMODULE user = GetModuleHandleW(L"user32.dll")) {
    using GetDpiForSystemFn = UINT(WINAPI*)();
    if (auto fn = reinterpret_cast<GetDpiForSystemFn>(
            reinterpret_cast<void*>(GetProcAddress(user, "GetDpiForSystem")))) {
      if (const UINT v = fn(); v > 0) dpi = v;
    }
  }
  const float scale = static_cast<float>(dpi) / 96.f;
  const float work_w = static_cast<float>(work.right - work.left) / scale;
  const float work_h = static_cast<float>(work.bottom - work.top) / scale;
  return {std::min(1440.f, work_w * 0.9f), std::min(900.f, work_h * 0.9f)};
}
void printBudgetReport(double startup_ms, double idle_cpu_delta_ms, const el::FrameWorkStats& fw) {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
  std::printf(
      "DSH_N_BUDGET startup_ms=%.2f private_bytes=%zu working_set_bytes=%zu idle_1500ms_cpu_ms=%.2f "
      "node_bytes=%zu frames=%llu compose=%llu memo_skips=%llu layout=%llu full_paint=%llu partial_paint=%llu\n",
      startup_ms,
      static_cast<size_t>(pmc.PrivateUsage),
      static_cast<size_t>(pmc.WorkingSetSize),
      idle_cpu_delta_ms,
      el::detail::nodeByteSize(),
      static_cast<unsigned long long>(fw.framesRendered),
      static_cast<unsigned long long>(fw.composeRuns),
      static_cast<unsigned long long>(fw.memoSkips),
      static_cast<unsigned long long>(fw.layoutRuns),
      static_cast<unsigned long long>(fw.fullPaintFrames),
      static_cast<unsigned long long>(fw.partialPaintFrames));
  std::fflush(stdout);
}
#else
void printBudgetReport(double startup_ms, double idle_cpu_delta_ms, const el::FrameWorkStats& fw) {
  std::printf(
      "DSH_N_BUDGET startup_ms=%.2f idle_1500ms_cpu_ms=%.2f "
      "node_bytes=%zu frames=%llu compose=%llu memo_skips=%llu layout=%llu full_paint=%llu partial_paint=%llu\n",
      startup_ms,
      idle_cpu_delta_ms,
      el::detail::nodeByteSize(),
      static_cast<unsigned long long>(fw.framesRendered),
      static_cast<unsigned long long>(fw.composeRuns),
      static_cast<unsigned long long>(fw.memoSkips),
      static_cast<unsigned long long>(fw.layoutRuns),
      static_cast<unsigned long long>(fw.fullPaintFrames),
      static_cast<unsigned long long>(fw.partialPaintFrames));
  std::fflush(stdout);
}
#endif

struct PrimaryActivationState {
  std::mutex mu;
  el::WindowPostToken win_token;
  bool pending_activate = false;
};

// 唤醒并前置主窗口（响应单实例二次启动激活与托盘单击）
void activateMainWindow(el::Window* cw) {
  if (!cw) return;
  cw->show();
#if defined(_WIN32)
  if (auto* hwnd = static_cast<HWND>(cw->nativeHandle())) {
    if (IsIconic(hwnd)) {
      ShowWindow(hwnd, SW_RESTORE);
    }
    SetForegroundWindow(hwnd);
  }
#endif
}

// 定位可执行文件同级 icons/ 目录下的打包图标文件（不存在时返回空串，Windows 自动回退至内嵌 IDI_ICON1）
std::filesystem::path resolveBundledIconPath(std::wstring_view filename) {
  std::filesystem::path exe_dir;
#if defined(_WIN32)
  wchar_t buf[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    exe_dir = std::filesystem::path(buf).parent_path();
  }
#elif defined(__linux__)
  char buf[4096]{};
  const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len > 0) {
    buf[len] = '\0';
    exe_dir = std::filesystem::path(buf).parent_path();
  }
#endif
  if (exe_dir.empty()) return {};
  const auto candidate = exe_dir / L"icons" / filename;
  std::error_code ec;
  return std::filesystem::exists(candidate, ec) ? candidate : std::filesystem::path{};
}

// 托盘交互宿主：响应托盘左键唤醒与右键菜单命令
struct TrayHost {
  enum Command : int {
    kShowWindow = 1,
    kNewSession = 2,
    kOpenSettings = 3,
    kQuit = 4,
  };
  el::App* app = nullptr;
  el::Window* main_window = nullptr;
  el::Tray* tray = nullptr;
  std::shared_ptr<dsh::ui::AppController> ctrl;
};

std::vector<el::TrayMenuItem> buildTrayMenuItems(const dsh::ui::AppController& ctrl) {
  return {
      {std::wstring(ctrl.tr(L"显示主窗口", L"Show Window")), TrayHost::kShowWindow, false, true, true},
      {std::wstring(ctrl.tr(L"新会话", L"New Session")), TrayHost::kNewSession},
      {std::wstring(ctrl.tr(L"设置", L"Settings")), TrayHost::kOpenSettings},
      {L"", 0, true},
      {std::wstring(ctrl.tr(L"退出", L"Quit")), TrayHost::kQuit},
  };
}

#if !defined(_WIN32)
// Linux 桌面环境下自动注册用户级 .desktop 入口身份（适配 xdg-desktop-portal 与任务栏图标）
void ensureLinuxDesktopIntegration() {
#if defined(__linux__)
  const char* home = std::getenv("HOME");
  const char* xdg_data = std::getenv("XDG_DATA_HOME");
  std::filesystem::path data_home;
  if (xdg_data && xdg_data[0] == '/') {
    data_home = std::filesystem::path(xdg_data);
  } else if (home && home[0] != '\0') {
    data_home = std::filesystem::path(home) / ".local" / "share";
  } else {
    return;
  }
  char exe_buf[4096]{};
  const ssize_t len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (len <= 0) return;
  exe_buf[len] = '\0';
  const std::filesystem::path exe_path(exe_buf);
  const std::filesystem::path apps_dir = data_home / "applications";
  const std::filesystem::path desktop_file = apps_dir / "dsh-native.desktop";
  std::error_code ec;
  std::filesystem::create_directories(apps_dir, ec);
  if (ec) return;
  const std::string exe_str = exe_path.string();
  if (exe_str.find('\n') != std::string::npos || exe_str.find('\r') != std::string::npos) return;
  const auto icon_path = resolveBundledIconPath(L"dsh-native-256.png");
  const std::string icon_str = icon_path.string();
  if (icon_str.find('\n') != std::string::npos || icon_str.find('\r') != std::string::npos) return;
  // 按 Freedesktop Desktop Entry 规范执行双层转义：先满足 string 值层反转义，再满足 Exec 引号参数层反转义，并转义 % 字段码
  std::string escaped_exe;
  for (char ch : exe_str) {
    if (ch == '%') {
      escaped_exe += "%%";
    } else if (ch == '\\') {
      escaped_exe += "\\\\\\\\";
    } else if (ch == '"' || ch == '$' || ch == '`') {
      escaped_exe += "\\\\";
      escaped_exe.push_back(ch);
    } else {
      escaped_exe.push_back(ch);
    }
  }
  std::string escaped_icon;
  for (char ch : icon_str) {
    if (ch == '\\') escaped_icon += "\\\\";
    else escaped_icon.push_back(ch);
  }
  std::string wm_class = exe_path.filename().string();
  if (wm_class.empty()) wm_class = "dsh_desktop";
  std::string content;
  content += "[Desktop Entry]\n";
  content += "Type=Application\n";
  content += "Name=DeepSeek Harness\n";
  content += "Exec=\"" + escaped_exe + "\"\n";
  if (!escaped_icon.empty()) content += "Icon=" + escaped_icon + "\n";
  content += "Terminal=false\n";
  content += "Categories=Development;Utility;\n";
  content += "StartupWMClass=" + wm_class + "\n";
  // 仅当内容变化或文件缺失时落盘，避免每次启动无谓写盘
  std::string existing;
  if (std::ifstream in(desktop_file, std::ios::binary); in.is_open()) {
    existing.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  if (existing != content) {
    if (std::ofstream out(desktop_file, std::ios::binary | std::ios::trunc); out.is_open()) {
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
  }
#endif
}

// Linux/macOS 桌面图标启动时安全继承用户登录 Shell 的环境变量（直接 fork+exec，带 2s poll 超时与哨兵边界）
void inheritLoginShellEnvironment() {
  const char* shell = std::getenv("SHELL");
  if (!shell || shell[0] != '/') shell = "/bin/sh";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(shell, ec) || ec) shell = "/bin/sh";

  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) return;

  constexpr char kStartMarker[] = "__DSH_ENV_START__";
  constexpr char kEndMarker[] = "__DSH_ENV_END__";
  const std::string script =
      "printf '%s\\0' '" + std::string(kStartMarker) + "'; "
      "(env -0 2>/dev/null || /usr/bin/env -0 2>/dev/null || "
      "awk 'BEGIN{for(k in ENVIRON) printf \"%s=%s%c\", k, ENVIRON[k], 0}'); "
      "printf '%s\\0' '" + std::string(kEndMarker) + "'";

  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::close(pipefd[1]);
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > 2) ::close(devnull);
    }
    char* const argv[] = {
        const_cast<char*>(shell),
        const_cast<char*>("-ilc"),
        const_cast<char*>(script.c_str()),
        nullptr,
    };
    ::execv(shell, argv);
    ::_exit(127);
  }
  ::close(pipefd[1]);
  if (pid < 0) {
    ::close(pipefd[0]);
    return;
  }

  std::string buf;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool timed_out = false;
  char chunk[4096];
  while (true) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      timed_out = true;
      break;
    }
    const int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    pollfd pfd{pipefd[0], POLLIN, 0};
    const int pr = ::poll(&pfd, 1, std::max(1, rem_ms));
    if (pr == 0) {
      timed_out = true;
      break;
    }
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    const ssize_t n = ::read(pipefd[0], chunk, sizeof(chunk));
    if (n <= 0) break;
    buf.append(chunk, static_cast<size_t>(n));
    if (buf.size() > 512 * 1024) break;
  }
  ::close(pipefd[0]);
  int status = 0;
  if (timed_out) {
    ::kill(pid, SIGKILL);
  }
  ::waitpid(pid, &status, 0);

  const std::string start_tok = std::string(kStartMarker) + '\0';
  const std::string end_tok = std::string(kEndMarker) + '\0';
  const size_t s_pos = buf.find(start_tok);
  if (s_pos == std::string::npos) return;
  size_t pos = s_pos + start_tok.size();
  const size_t e_pos = buf.find(end_tok, pos);
  const size_t limit = (e_pos == std::string::npos) ? buf.size() : e_pos;

  while (pos < limit) {
    size_t end = buf.find('\0', pos);
    if (end == std::string::npos || end > limit) end = limit;
    std::string_view entry(buf.data() + pos, end - pos);
    if (const size_t eq = entry.find('='); eq != std::string_view::npos && eq > 0) {
      std::string key(entry.substr(0, eq));
      std::string val(entry.substr(eq + 1));
      if (key != "PWD" && key != "SHLVL" && key != "_") {
        setenv(key.c_str(), val.c_str(), 1);
      }
    }
    pos = end + 1;
  }
}
#endif

void emergencyReleaseInputsOnCrash() noexcept {
#if defined(_WIN32)
  // 崩溃态纯无锁释放所有仍处于按下状态的修饰键与鼠标键，避免异常退出遗留卡键（低级钩子随进程终止由系统回收）
  constexpr WORD kMods[] = {VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN};
  INPUT seq[16]{};
  UINT n = 0;
  for (WORD vk : kMods) {
    if ((GetAsyncKeyState(vk) & 0x8000) != 0) {
      seq[n].type = INPUT_KEYBOARD;
      seq[n].ki.wVk = vk;
      seq[n].ki.dwFlags = KEYEVENTF_KEYUP;
      ++n;
    }
  }
  if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) { seq[n].type = INPUT_MOUSE; seq[n++].mi.dwFlags = MOUSEEVENTF_LEFTUP; }
  if ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) { seq[n].type = INPUT_MOUSE; seq[n++].mi.dwFlags = MOUSEEVENTF_RIGHTUP; }
  if ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0) { seq[n].type = INPUT_MOUSE; seq[n++].mi.dwFlags = MOUSEEVENTF_MIDDLEUP; }
  if (n > 0) SendInput(n, seq, sizeof(INPUT));
#endif
}

// 顶层异常逃出会话主体后仍要读取的恢复上下文（由 runDesktopMain 在最早时机填充）。
std::filesystem::path g_recovery_home;
std::string g_recovery_language;
std::wstring g_recovery_command_line;
std::optional<dsh::compat::CredentialsDocumentFailure> g_credentials_failure;
std::wstring g_recovery_working_directory;
dsh::app::CrashReportPhase g_recovery_phase = dsh::app::CrashReportPhase::Startup;

// crash_guard 写完可读报告与 minidump 后回调（运行在崩溃线程：栈可能未展开、堆与锁可能不可用）：
// 只用 Win32 与静态缓冲弹系统消息框（是=重启、否=退出）；不建 elcpp 窗口、不分配堆、不写日志。
el::SingleInstance* g_single_instance = nullptr;

// runDesktopMain 返回（single 析构）前把指针清空，避免后续崩溃路径解引用已析构对象。
struct SingleInstancePointerGuard {
  ~SingleInstancePointerGuard() { g_single_instance = nullptr; }
};

void releaseSingleInstanceForRecovery() {
  if (g_single_instance != nullptr) g_single_instance->release();
}

void showCrashRecoveryPanel(const char* message, const wchar_t* report_path) {
#if defined(_WIN32)
  static wchar_t detail[1024];
  const int wchars = MultiByteToWideChar(CP_UTF8, 0, message != nullptr ? message : "", -1, detail, 1024);
  if (wchars <= 0) detail[0] = L'\0';
  static wchar_t text[4096];
  std::swprintf(text, std::size(text),
                L"DeepSeek Harness 意外停止 / stopped unexpectedly.\n\n%ls\n\n"
                L"诊断报告 / Diagnostic report:\n%ls\n\n"
                L"[是 / Yes] 重启 Restart    [否 / No] 退出 Exit",
                detail, report_path != nullptr && report_path[0] != L'\0' ? report_path : L"(none)");
  if (MessageBoxW(nullptr, text, L"DeepSeek Harness", MB_YESNO | MB_ICONERROR | MB_SETFOREGROUND) != IDYES) return;
  if (g_recovery_command_line.empty()) return;
  releaseSingleInstanceForRecovery();
  static wchar_t command[32768];
  if (g_recovery_command_line.size() + 1 >= std::size(command)) return;
  wcscpy_s(command, g_recovery_command_line.c_str());
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const wchar_t* cwd = g_recovery_working_directory.empty() ? nullptr : g_recovery_working_directory.c_str();
  if (CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, cwd, &si, &pi)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
#endif
}

#if !defined(_WIN32)
// 用 POSIX 单引号规则重建重启命令行，并剔除上一进程的一次性凭据提示参数。
std::wstring buildPosixRelaunchCommandLine(int argc, char** argv) {
  std::wstring out;
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg(argv[i] != nullptr ? argv[i] : "");
    if (i > 0 && arg == "--credentials-reset") continue;
    std::wstring token;
    bool needs_quote = arg.empty();
    for (const char ch : arg) {
      if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\'' || ch == '"' || ch == '\\' ||
          ch == '$' || ch == '`' || ch == '*' || ch == '?' || ch == '(' || ch == ')' || ch == '&' || ch == '|' ||
          ch == ';' || ch == '<' || ch == '>' || ch == '#' || ch == '~' || ch == '!' || ch == '{' || ch == '}' ||
          ch == '[' || ch == ']') {
        needs_quote = true;
        break;
      }
    }
    const std::wstring wide = dsh::utf::utf8ToWide(arg);
    if (needs_quote) {
      token.push_back(L'\'');
      for (const wchar_t ch : wide) {
        if (ch == L'\'') token += L"'\\''";
        else token.push_back(ch);
      }
      token.push_back(L'\'');
    } else {
      token = wide;
    }
    if (!out.empty()) out.push_back(L' ');
    out += token;
  }
  return out;
}
#endif

}  // namespace

// 会话主体：正常启动、ui 事件循环与清理都在这里；致命异常交给文件末尾的 main 包装进入恢复面板。
int runDesktopMain(int argc, char** argv) {
  // 便携版/Linux 自替换模式必须在抢占单实例互斥锁之前拦截执行并退出
  if (auto update_rc = dsh::update::tryRunPortableSelfUpdateFromArgs(argc, argv)) {
    return *update_rc;
  }

  const auto t_start = std::chrono::steady_clock::now();
#if !defined(_WIN32)
  inheritLoginShellEnvironment();
  ensureLinuxDesktopIntegration();
#endif

  dsh::log::Config log_cfg;
  log_cfg.min_level = dsh::log::Level::Info;
  dsh::log::configure(log_cfg);
#if defined(_WIN32)
  // 恢复面板的“重启”沿用当前命令行，但不继承上一次重置留下的一次性提示参数。
  g_recovery_command_line = dsh::compat::CredentialStore::relaunchCommandLine(GetCommandLineW(), false);
  {
    std::error_code cwd_ec;
    const std::filesystem::path startup_cwd = std::filesystem::current_path(cwd_ec);
    if (!cwd_ec) g_recovery_working_directory = startup_cwd.wstring();  // 重启时显式沿用最初工作目录
  }
#else
  g_recovery_command_line = buildPosixRelaunchCommandLine(argc, argv);
  {
    std::error_code cwd_ec;
    const std::filesystem::path startup_cwd = std::filesystem::current_path(cwd_ec);
    if (!cwd_ec) g_recovery_working_directory = dsh::utf::utf8ToWide(startup_cwd.string());
  }
#endif

  bool smoke_exit = false;
  bool budget_mode = false;
  std::optional<std::filesystem::path> override_home;
  std::string initial_session_id;
  std::string initial_tab;
  std::string initial_settings;
  std::string initial_models_open;
  std::string initial_page;
  std::string initial_schedule_id;
  std::string initial_dock_schedule_id;
  bool initial_schedule_create = false;
  bool credentials_reset_notice = false;
  std::string force_theme;
  int preview_turn = 0;
  std::string screenshot_path;
  int screenshot_delay_ms = 800;
  int screenshot_width = 0;
  int screenshot_height = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--smoke-exit") {
      smoke_exit = true;
    } else if (arg == "--budget") {
      budget_mode = true;
    } else if (arg == "--dsh-home" && i + 1 < argc) {
      override_home = std::filesystem::path(dsh::utf::utf8ToWide(argv[++i]));
    } else if (arg == "--session" && i + 1 < argc) {
      initial_session_id = argv[++i];
    } else if (arg == "--tab" && i + 1 < argc) {
      initial_tab = argv[++i];
    } else if (arg == "--open-settings" && i + 1 < argc) {
      initial_settings = argv[++i];
    } else if (arg == "--models-open" && i + 1 < argc) {
      initial_models_open = argv[++i];
    } else if (arg == "--page" && i + 1 < argc) {
      initial_page = argv[++i];
    } else if (arg == "--schedule-id" && i + 1 < argc) {
      initial_schedule_id = argv[++i];
    } else if (arg == "--open-dock-schedule" && i + 1 < argc) {
      initial_dock_schedule_id = argv[++i];
    } else if (arg == "--schedule-create") {
      initial_schedule_create = true;
    } else if (arg == "--credentials-reset") {
      credentials_reset_notice = true;
    } else if (arg == "--theme" && i + 1 < argc) {
      force_theme = argv[++i];
    } else if (arg == "--preview-turn" && i + 1 < argc) {
      preview_turn = std::atoi(argv[++i]);
    } else if (arg == "--screenshot" && i + 1 < argc) {
      screenshot_path = argv[++i];
    } else if (arg == "--screenshot-delay-ms" && i + 1 < argc) {
      screenshot_delay_ms = std::max(0, std::atoi(argv[++i]));
    } else if (arg == "--window-size" && i + 1 < argc) {
      int w = 0;
      int h = 0;
      if (std::sscanf(argv[++i], "%dx%d", &w, &h) == 2 && w >= 640 && h >= 480) {
        screenshot_width = w;
        screenshot_height = h;
      }
    }
  }
  const bool screenshot_mode = !screenshot_path.empty();

  const std::filesystem::path dsh_home = dsh::compat::resolveDshHome(override_home);
  g_recovery_home = dsh_home;

#if defined(_WIN32)
  // 只有 packaged 构建或 DSH_DESKTOP_DEV_APP=1 的开发构建才 setAsDefaultProtocolClient('dsh')。
  // DSH-N 用更新模块的安装形态检测映射 isPackaged：CMake 构建树内是 DevBuild，安装版/便携版不是。
  bool protocol_registration_enabled = false;
  {
    const char* dev_flag = std::getenv("DSH_DESKTOP_DEV_APP");
    protocol_registration_enabled =
        (dev_flag != nullptr && std::string_view(dev_flag) == "1") ||
        dsh::update::detectInstallMode(dsh::update::currentExecutablePath()) !=
            dsh::update::UpdateInstallMode::DevBuild;
  }
#endif

  auto activation_state = std::make_shared<PrimaryActivationState>();
  el::SingleInstance single(L"dsh-native-desktop-v1");
  g_single_instance = &single;
  SingleInstancePointerGuard single_pointer_guard;
  if (!smoke_exit && !budget_mode && !screenshot_mode && !override_home.has_value()) {
    const bool is_primary = single.acquire([activation_state](std::wstring_view) {
      // 二次启动（无论携带什么 dsh:// URL）都只前置已有主窗口；
      // dsh://open 精确过滤属于 open-url（macOS）路径，不能用来吞掉 Windows 二次启动的聚焦。
      el::WindowPostToken tok;
      {
        std::lock_guard<std::mutex> lk(activation_state->mu);
        tok = activation_state->win_token;
        if (!tok.valid()) {
          activation_state->pending_activate = true;
          return;
        }
      }
      el::postToWindow(
          tok,
          []() { activateMainWindow(el::currentWindow()); },
          el::PostScope::CallbackOnly);
    });
    if (!is_primary) {
      single.sendToPrimary(L"activate");
      return 0;
    }
  }

  // 在构造 AppController 之前即安装崩溃守卫，覆盖启动期与插件加载期崩溃
  dsh::app::installCrashGuard(dsh_home / L"crashes", 5);
  dsh::app::setCrashCleanupHook(&emergencyReleaseInputsOnCrash);
  dsh::app::setCrashRecoveryHook(&showCrashRecoveryPanel);
  // 原生崩溃报告头的 locale：语言未确定前按系统 locale。
  dsh::app::setCrashGuardLocale(dsh::app::recoveryLocaleId(""));
  // 启动时保留最新十份 crash-*.log 并删除更早的（只动严格匹配命名规则的文件）
  dsh::app::pruneCrashReports(dsh_home / L"crashes");

  auto ctrl = std::make_shared<dsh::ui::AppController>(override_home);
  if (!ctrl->workspaceRegistryError().empty()) {
    const std::wstring message = L"工作区数据加载失败，DeepSeek Harness 无法启动。\n\n"
        L"Workspace data could not be loaded; startup has been aborted.\n\n"
        + dsh::utf::utf8ToWide(ctrl->workspaceRegistryError());
    MessageBoxW(nullptr, message.c_str(), L"DeepSeek Harness", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return 1;
  }
  g_recovery_language = ctrl->config().language;
  dsh::app::setCrashGuardLocale(dsh::app::recoveryLocaleId(g_recovery_language));
  // 凭据文档被拒绝时进入专用恢复流程：先在这里抛出，让栈展开释放单实例锁后再弹恢复面板。
  // 读取/权限失败不是文档内容问题，仍走通用启动失败恢复（不提供针对文档的重置）。
  if (auto inspected = dsh::compat::CredentialStore::inspectDocument(dsh_home / ".credentials.yaml"); !inspected) {
    throw std::runtime_error("credentials document could not be read: " + inspected.error().message);
  } else if (inspected.value().has_value()) {
    g_credentials_failure = *inspected.value();
    throw std::runtime_error(dsh::compat::CredentialStore::describeDocumentFailure(*inspected.value()));
  }
  if (preview_turn > 0) {
    ctrl->setPreviewTurnOverride(preview_turn);
  }
  if (!initial_models_open.empty()) {
    ctrl->setInitialModelsEditor(initial_models_open);
  }
  if (force_theme == "light") ctrl->setTransientThemeOverride(false);
  else if (force_theme == "dark") ctrl->setTransientThemeOverride(true);
  // 窗口与 D2D/字体初始化之前即启动后台并行扫盘，最大化重叠 I/O 与图形初始化窗口
  ctrl->startInitialLoad(initial_session_id, initial_dock_schedule_id);

  el::AppConfig app_cfg;
  app_cfg.dark = ctrl->isDarkTheme();
  app_cfg.targetFps = 0;  // 跟随当前屏幕刷新率（跨屏或修改显示器刷新率时自动同步）
#if defined(_WIN32)
  // 离屏截图必须走 WIC 软件位图目标，硬件 D2D 表面不提供可读回像素。
  if (screenshot_mode) app_cfg.backend = el::GraphicsBackend::D2DSoftware;
#endif

  el::WindowConfig win_cfg;
  win_cfg.title = L"DeepSeek Harness";
#if defined(_WIN32)
  win_cfg.size = resolveInitialWindowSize();
#else
  win_cfg.size = {1440.f, 900.f};
#endif
  win_cfg.customChrome = true;
  win_cfg.chromeThemeMode = el::ChromeThemeMode::FollowTheme;
  win_cfg.placement = el::WindowPlacement::Center;
  if (screenshot_width > 0 && screenshot_height > 0) {
    win_cfg.size = {static_cast<float>(screenshot_width), static_cast<float>(screenshot_height)};
  }
#if !defined(_WIN32)
  // Linux 无 .rc 内嵌资源，显式绑定透明 PNG 作为窗口/任务栏图标
  if (const auto win_icon = resolveBundledIconPath(L"dsh-native-256.png"); !win_icon.empty()) {
    win_cfg.iconFile = win_icon.string();
  }
#endif

  el::App app(app_cfg);
  ctrl->bindAuxApp(&app);
  dsh::ui::applyDshThemeTokens(ctrl->isDarkTheme(),
                               ctrl->config().text_font_family,
                               ctrl->config().code_font_family);

  TrayHost tray_host{&app, nullptr, nullptr, ctrl};
  bool last_tray_dark = ctrl->isDarkTheme();
  std::string last_tray_lang = ctrl->config().language;

  bool bound = false;
  double startup_ms = 0.0;
  auto* win = app.openWindow(win_cfg, [&]() {
    if (!bound) {
      bound = true;
      startup_ms = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - t_start)
                       .count();
      if (auto* cw = el::currentWindow()) {
        cw->setChromeAppearance(ctrl->isDarkTheme(),
                                ctrl->isDarkTheme() ? el::Color(0xFF2A2A2Eu) : el::Color(0xFFDCE1EAu));
      }
      const auto post_token = el::currentWindowPostToken();
      ctrl->bindWindow(post_token);
      // 重置凭据后的首次启动在主窗口提示一次；后续重启不再携带该参数。
      if (credentials_reset_notice) ctrl->announceCredentialsReset();
      // 主窗口已呈现：原生崩溃的可读报告改记 phase=running。
      g_recovery_phase = dsh::app::CrashReportPhase::Running;
      dsh::app::setCrashGuardRunning(true);
#if defined(_WIN32)
      // DSH-N 的 packaged 判定复用更新模块的安装形态检测（构建树内为 DevBuild）。只有安装形态或
      // 显式 DSH_DESKTOP_DEV_APP=1 的开发构建才写 HKCU\Software\Classes\dsh，并照旧跳过 smoke/budget/--dsh-home。
      if (protocol_registration_enabled && !smoke_exit && !budget_mode && !override_home.has_value()) {
        if (auto* platform = el::platformOrNull()) {
          const el::Platform::UriSchemeInfo scheme = platform->queryUriScheme(L"dsh");
          if (!scheme.matchesCurrentApp) platform->registerUriScheme(L"dsh", L"DeepSeek Harness");
        }
      }
#endif
      if (!smoke_exit && !budget_mode && !screenshot_mode) {
        ctrl->startUpdateSchedule();
      }
      {
        bool need_activate = false;
        {
          std::lock_guard<std::mutex> lk(activation_state->mu);
          activation_state->win_token = post_token;
          need_activate = activation_state->pending_activate;
          activation_state->pending_activate = false;
        }
        if (need_activate) {
          activateMainWindow(el::currentWindow());
        }
      }
      if (force_theme == "light") ctrl->setTransientThemeOverride(false);
      else if (force_theme == "dark") ctrl->setTransientThemeOverride(true);
      if (!initial_settings.empty()) {
        if (initial_settings == "plugins") {
          ctrl->openPluginsPage();
        } else if (initial_settings.starts_with("plugins:")) {
          ctrl->openPluginsPage(initial_settings.substr(8));
        } else {
          using dsh::ui::SettingsSection;
          SettingsSection sec = SettingsSection::General;
          if (initial_settings == "account") sec = SettingsSection::Account;
          else if (initial_settings == "models") sec = SettingsSection::Models;
          else if (initial_settings == "presets") sec = SettingsSection::Presets;
          else if (initial_settings == "pluginsettings") sec = SettingsSection::PluginSettings;
          ctrl->openSettings(sec);
        }
      }
      if (initial_page == "schedules") {
        ctrl->setActivePage(dsh::ui::MainPage::Schedules);
      }
      if (initial_schedule_create) {
        ctrl->openScheduleCreateInline();
      } else if (!initial_schedule_id.empty()) {
        ctrl->openScheduleDetail(initial_schedule_id);
      }

      // 按配置动态安装窗口级全部快捷键绑定（支持设置弹窗实时重绑定与恢复默认）
      ctrl->applyShortcutBindings();
#ifdef EL_ENABLE_INSPECTOR
      el::setGlobalKeyHandler([](el::Event& e) { return el::devtools::handleInspectorShortcut(e); });
#endif
    }

    // 响应式同步托盘主题与右键菜单语言（切换浅色/深色或 8 语种时即时热更新）
    if (tray_host.tray) {
      const bool cur_dark = ctrl->isDarkTheme();
      if (cur_dark != last_tray_dark) {
        last_tray_dark = cur_dark;
        tray_host.tray->setDarkMode(cur_dark);
      }
      const auto& cur_lang = ctrl->config().language;
      if (cur_lang != last_tray_lang) {
        last_tray_lang = cur_lang;
        tray_host.tray->setMenu(buildTrayMenuItems(*ctrl));
      }
    }

    dsh::ui::renderWorkbench(ctrl);
  });
  // 窗口创建失败属于“主窗口创建失败”类致命错误：抛给顶层进入恢复面板，而不是继续跑空循环。
  if (!win) throw std::runtime_error("The main window could not be created.");

  // 常规桌面启动时创建常驻系统托盘，采用无角标高对比托盘专用图标
  tray_host.main_window = win;
  if (win && !smoke_exit && !budget_mode && !screenshot_mode) {
    ctrl->bindUpdateHostCallbacks(
        [&app, win]() {
          app.post(win, [win]() { activateMainWindow(win); });
        },
        [&app]() { app.quit(); },
        [win]() {
          return win && win->isVisible() && win->windowState() != el::WindowState::Minimized;
        });
    // 主窗失焦时自动取消进行中的语音录音；重获焦点时同步外部配置并触发更新与 Forge 节流刷新
    win->setActivationChangedHandler([&app, win, ctrl](bool active) {
      if (!active) {
        app.post(win, [ctrl]() { ctrl->onWindowDeactivated(); });
        return;
      }
      app.post(win, [ctrl]() {
        ctrl->syncExternalSharedConfigIfNeeded();
        ctrl->onWindowActivatedForUpdateCheck();
        ctrl->onWindowActivatedForForgeRefresh();
        ctrl->onWindowActivatedForCuaStatus();
      });
    });
  }
  el::Tray* tray = nullptr;
  if (!smoke_exit && !budget_mode && !screenshot_mode && win) {
    el::TrayConfig tray_cfg;
    tray_cfg.id = "dsh-native";
    tray_cfg.tooltip = L"DeepSeek Harness (Native)";
    tray_cfg.darkMenu = ctrl->isDarkTheme();
#if defined(_WIN32)
    if (const auto tray_icon = resolveBundledIconPath(L"dsh-native-tray.ico"); !tray_icon.empty()) {
      tray_cfg.iconFile = tray_icon.wstring();
    }
#else
    if (const auto tray_icon = resolveBundledIconPath(L"dsh-native-tray-64.png"); !tray_icon.empty()) {
      tray_cfg.iconFile = tray_icon.wstring();
    }
#endif
    tray_cfg.menu = buildTrayMenuItems(*ctrl);
    tray_cfg.user = &tray_host;
    tray_cfg.onActivate = [](void* user) {
      auto* h = static_cast<TrayHost*>(user);
      activateMainWindow(h->main_window);
    };
    tray_cfg.onCommand = [](void* user, int cmd) {
      auto* h = static_cast<TrayHost*>(user);
      switch (cmd) {
        case TrayHost::kShowWindow:
          activateMainWindow(h->main_window);
          break;
        case TrayHost::kNewSession:
          activateMainWindow(h->main_window);
          h->app->post(h->main_window, [c = h->ctrl]() { c->createNewSession(); });
          break;
        case TrayHost::kOpenSettings:
          activateMainWindow(h->main_window);
          h->app->post(h->main_window, [c = h->ctrl]() { c->openSettings(dsh::ui::SettingsSection::General); });
          break;
        case TrayHost::kQuit:
          // 托盘回调已位于 UI 线程，直接走退出检查（无活跃/定时任务时立即 quit，有任务时拉起主窗弹确认框）
          h->ctrl->requestAppQuit(
              [w = h->main_window]() { activateMainWindow(w); },
              [a = h->app]() { a->quit(); });
          break;
        default:
          break;
      }
    };
    tray = app.createTray(tray_cfg);
    tray_host.tray = tray;
    if (tray) {
      // 托盘创建成功后，关闭窗口默认收起至系统托盘（首次收起时推送一次系统原生提示）
      win->setCloseHandler(&tray_host, [](void* user) -> bool {
        auto* h = static_cast<TrayHost*>(user);
        if (h->main_window) h->main_window->hide();
        if (h->ctrl && !h->ctrl->config().tray_notice_shown) {
          el::SystemNotification notice;
          notice.title = L"DeepSeek Harness";
          notice.body = std::wstring(h->ctrl->tr(
              L"应用已最小化至系统托盘并在后台运行，右键托盘图标可完全退出。",
              L"Minimized to system tray in background. Right-click the tray icon to quit."));
          notice.level = 0;
          h->ctrl->markTrayNoticeShown();
          // WM_CLOSE 回调位于 WndProc 中，此时无活跃 ViewScope，必须通过窗口级 post 投递后再访问 el::platform()
          if (h->app && h->main_window) {
            h->app->post(h->main_window, [notice = std::move(notice)]() {
              el::platform().showSystemNotification(notice);
            });
          }
        }
        return false;
      });
    } else {
      // 无可用系统托盘时（如 Linux GNOME/Wayland 无 StatusNotifierWatcher），异步投递退出检查，避免在 WndProc 同步 quit
      win->setCloseHandler(&tray_host, [](void* user) -> bool {
        auto* h = static_cast<TrayHost*>(user);
        if (!h || !h->ctrl || !h->app || !h->main_window) return true;
        h->app->post(h->main_window, [ctrl = h->ctrl, w = h->main_window, a = h->app]() {
          ctrl->requestAppQuit(
              [w]() { activateMainWindow(w); },
              [a]() { a->quit(); });
        });
        return false;
      });
    }
  }

  if (smoke_exit && win) {
    app.post(win, [&]() { app.quit(); });
  }

  auto sleepStoppable = [](std::stop_token st, std::chrono::milliseconds dur) -> bool {
    std::mutex mu;
    std::condition_variable_any cv;
    std::unique_lock lk(mu);
    return !cv.wait_for(lk, st, dur, [&]() { return st.stop_requested(); });
  };

  std::jthread tab_thread;
  if (initial_tab == "trajectory" && win) {
    tab_thread = std::jthread([&, sleepStoppable](std::stop_token st) {
      if (!sleepStoppable(st, std::chrono::milliseconds(1200))) return;
      app.post(win, [&]() { ctrl->setConversationTab(dsh::ui::ConversationTab::Trajectory); });
    });
  }

  std::jthread budget_thread;
  if (budget_mode && win) {
    budget_thread = std::jthread([&, sleepStoppable](std::stop_token st) {
      // 等待首屏与 ~/.dsh（及可选超长会话流式加载）进入稳态，再采样 1500ms 纯空闲窗口 CPU 消耗
      if (!sleepStoppable(st, std::chrono::milliseconds(initial_session_id.empty() ? 600 : 2000))) return;
#if defined(_WIN32)
      const double cpu0 = processCpuTimeMs();
      if (!sleepStoppable(st, std::chrono::milliseconds(1500))) return;
      const double idle_cpu = processCpuTimeMs() - cpu0;
#else
      if (!sleepStoppable(st, std::chrono::milliseconds(1500))) return;
      const double idle_cpu = 0.0;
#endif
      // 在 UI 线程当前视图上下文中读取 FrameWorkStats 后输出预算报告并退出
      app.post(win, [&app, startup_ms, idle_cpu]() {
        printBudgetReport(startup_ms, idle_cpu, el::currentFrameWorkStats());
        app.quit();
      });
    });
  }

  bool screenshot_ok = false;
  std::jthread screenshot_thread;
  if (screenshot_mode && win) {
    screenshot_thread = std::jthread([&, sleepStoppable](std::stop_token st) {
      if (!sleepStoppable(st, std::chrono::milliseconds(screenshot_delay_ms))) return;
      app.post(win, [&app, win, path = screenshot_path, &screenshot_ok]() {
        screenshot_ok = app.captureWindowPng(win, path);
        if (!screenshot_ok) {
          std::fprintf(stderr, "[screenshot] captureWindowPng failed: %s\n", path.c_str());
        }
        app.quit();
      });
    });
  }

  const int rc = app.run();
  if (tab_thread.joinable()) {
    tab_thread.request_stop();
    tab_thread.join();
  }
  if (budget_thread.joinable()) {
    budget_thread.request_stop();
    budget_thread.join();
  }
  if (screenshot_thread.joinable()) {
    screenshot_thread.request_stop();
    screenshot_thread.join();
  }
  if (tray) {
    app.destroyTray(tray);
  }
  dsh::app::setCrashCleanupHook(nullptr);
  ctrl->shutdown();
  // 在后台任务、会话锁与持久化完全排空后再释放单实例锁，防止新实例抢占未落盘文件
  single.release();
  // 所有数据已落盘且单实例锁已释放，在进程退出最后一步移交 NSIS 安装器或便携自替换器
  if (auto handoff = ctrl->takePendingUpdateHandoff()) {
    if (auto lr = dsh::update::launchUpdateHandoff(*handoff); !lr) {
      dsh::log::error("update", "launchUpdateHandoff failed: " + lr.error().message);
      dsh::update::writeInstallFailureRecord(
          handoff->error_file, handoff->version, lr.error().code, lr.error().message, handoff->installer_exe);
    }
  }
  if (screenshot_mode && !screenshot_ok) return 1;
  return rc;
}

// 最外层：任何从会话主体逃出的 C++ 异常（启动/主窗口/事件循环）都进入致命恢复流程；
// 原生 SEH 崩溃不走这里，由 crash_guard 落 minidump 与同目录的可读 crash-*.log。
int main(int argc, char** argv) {
  auto recoveryOptions = []() {
    dsh::app::FatalRecoveryOptions options;
    options.dsh_home = g_recovery_home.empty() ? dsh::compat::resolveDshHome(std::nullopt) : g_recovery_home;
    options.app_version = DSH_APP_VERSION;
    options.language = g_recovery_language;
    options.command_line = g_recovery_command_line;
    options.credentials_failure = g_credentials_failure;
    options.working_directory = g_recovery_working_directory;
    options.phase = g_recovery_phase;
    return options;
  };
  try {
    return runDesktopMain(argc, argv);
  } catch (const std::exception& failure) {
    dsh::log::error("desktop", std::string("fatal error: ") + failure.what());
    return dsh::app::runFatalRecovery(recoveryOptions(), failure.what());
  } catch (...) {
    dsh::log::error("desktop", "fatal error: unknown exception");
    return dsh::app::runFatalRecovery(recoveryOptions(), "Unknown exception");
  }
}
