#include "exec/runtime/shell_probe.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "exec/runtime/child_environment.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace dsh::exec {

namespace {

#if defined(_WIN32)
std::wstring searchWindowsExecutable(const wchar_t* exe_name) {
  wchar_t buf[MAX_PATH * 2]{};
  const DWORD n = SearchPathW(nullptr, exe_name, nullptr, MAX_PATH * 2, buf, nullptr);
  if (n > 0 && n < MAX_PATH * 2) {
    return std::wstring(buf, n);
  }
  return {};
}

std::wstring getEnvWide(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need <= 1) return {};
  std::wstring val(need - 1, L'\0');
  GetEnvironmentVariableW(name, val.data(), need);
  return val;
}

bool fileExistsWide(const std::filesystem::path& p) {
  // 使用 GetFileAttributesW 而非 is_regular_file，兼容 Store App Execution Alias 重解析点
  const DWORD attr = GetFileAttributesW(p.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool isWindowsAppsPath(std::wstring_view path) {
  std::wstring lower(path);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return lower.find(L"\\windowsapps\\") != std::wstring::npos ||
         lower.find(L"/windowsapps/") != std::wstring::npos;
}

// 探测 PowerShell 7：优先标准 MSI/便携版安装路径（确保 Job Object 进程树约束），最后回退 Store MSIX 别名
std::wstring resolveWindowsPwsh7() {
  for (const wchar_t* env_key : {L"ProgramFiles", L"ProgramW6432"}) {
    const auto base = getEnvWide(env_key);
    if (!base.empty()) {
      const std::filesystem::path candidate = std::filesystem::path(base) / L"PowerShell" / L"7" / L"pwsh.exe";
      if (fileExistsWide(candidate)) {
        return candidate.wstring();
      }
    }
  }

  std::wstring store_alias;
  const std::wstring path_env = getEnvWide(L"PATH");
  size_t pos = 0;
  while (pos < path_env.size()) {
    size_t next = path_env.find(L';', pos);
    if (next == std::wstring::npos) next = path_env.size();
    std::wstring entry = path_env.substr(pos, next - pos);
    pos = next + 1;
    while (!entry.empty() && (entry.front() == L' ' || entry.front() == L'\t' || entry.front() == L'"')) {
      entry.erase(entry.begin());
    }
    while (!entry.empty() && (entry.back() == L' ' || entry.back() == L'\t' || entry.back() == L'"')) {
      entry.pop_back();
    }
    if (entry.empty()) continue;
    const std::filesystem::path candidate = std::filesystem::path(entry) / L"pwsh.exe";
    if (!fileExistsWide(candidate)) continue;
    const std::wstring full = candidate.wstring();
    if (!isWindowsAppsPath(full)) {
      return full;
    }
    if (store_alias.empty()) {
      store_alias = full;
    }
  }

  if (!store_alias.empty()) return store_alias;
  return searchWindowsExecutable(L"pwsh.exe");
}

ShellRuntimeInfo probeWindowsImpl() {
  ShellRuntimeInfo info;
  if (const auto rg = searchWindowsExecutable(L"rg.exe"); !rg.empty()) {
    info.ripgrep_path = utf::wideToUtf8(rg);
  } else {
    // 若系统 PATH 无 rg.exe，探测可执行文件同目录及 bin/ 子目录内置的 ripgrep
    wchar_t exe_buf[MAX_PATH * 2]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH * 2);
    if (exe_len > 0 && exe_len < MAX_PATH * 2) {
      const std::filesystem::path exe_dir = std::filesystem::path(std::wstring(exe_buf, exe_len)).parent_path();
      for (const std::filesystem::path& cand : {exe_dir / L"rg.exe", exe_dir / L"bin" / L"rg.exe"}) {
        if (fileExistsWide(cand)) {
          info.ripgrep_path = utf::wideToUtf8(cand.wstring());
          break;
        }
      }
    }
  }

  // 优先级 1：PowerShell 7 (pwsh.exe)
  std::wstring pwsh = resolveWindowsPwsh7();
  if (!pwsh.empty()) {
    info.kind = ShellKind::Pwsh7;
    info.executable_path = utf::wideToUtf8(pwsh);
    info.display_name = "PowerShell 7 (pwsh.exe)";
    return info;
  }

  // 优先级 2：Windows PowerShell 5.1 (powershell.exe)
  std::wstring ps5 = searchWindowsExecutable(L"powershell.exe");
  if (ps5.empty()) {
    const auto sys_root = getEnvWide(L"SystemRoot");
    if (!sys_root.empty()) {
      std::filesystem::path candidate =
          std::filesystem::path(sys_root) / L"System32" / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
      if (fileExistsWide(candidate)) {
        ps5 = candidate.wstring();
      }
    }
  }
  if (!ps5.empty()) {
    info.kind = ShellKind::PowerShell5;
    info.executable_path = utf::wideToUtf8(ps5);
    info.display_name = "Windows PowerShell 5.1 (powershell.exe)";
    return info;
  }

  // 优先级 3：命令提示符兜底 (cmd.exe)
  std::wstring cmd = getEnvWide(L"ComSpec");
  if (cmd.empty() || !fileExistsWide(cmd)) {
    cmd = searchWindowsExecutable(L"cmd.exe");
  }
  if (cmd.empty()) {
    cmd = L"cmd.exe";
  }
  info.kind = ShellKind::Cmd;
  info.executable_path = utf::wideToUtf8(cmd);
  info.display_name = "Windows Command Prompt (cmd.exe)";
  return info;
}
#else
std::string searchPosixExecutable(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (!path_env) return {};
  std::string_view sv(path_env);
  size_t pos = 0;
  while (pos < sv.size()) {
    size_t next = sv.find(':', pos);
    if (next == std::string_view::npos) next = sv.size();
    std::string dir(sv.substr(pos, next - pos));
    if (!dir.empty()) {
      if (dir.back() != '/') dir.push_back('/');
      dir.append(name);
      if (::access(dir.c_str(), X_OK) == 0) return dir;
    }
    pos = next + 1;
  }
  return {};
}

ShellRuntimeInfo probePosixImpl() {
  ShellRuntimeInfo info;
  info.ripgrep_path = searchPosixExecutable("rg");
  for (const char* bash_candidate : {"/bin/bash", "/usr/bin/bash"}) {
    if (::access(bash_candidate, X_OK) == 0) {
      info.kind = ShellKind::PosixBash;
      info.executable_path = bash_candidate;
      info.display_name = "GNU Bash";
      return info;
    }
  }
  if (auto b = searchPosixExecutable("bash"); !b.empty()) {
    info.kind = ShellKind::PosixBash;
    info.executable_path = std::move(b);
    info.display_name = "GNU Bash";
    return info;
  }
  info.kind = ShellKind::PosixSh;
  info.executable_path = "/bin/sh";
  info.display_name = "POSIX sh";
  return info;
}
#endif

}  // namespace

const ShellRuntimeInfo& detectHostShellRuntime() {
#if defined(_WIN32)
  static const ShellRuntimeInfo cached = probeWindowsImpl();
#else
  static const ShellRuntimeInfo cached = probePosixImpl();
#endif
  return cached;
}

std::string_view wireShellImplName(ShellKind kind) noexcept {
  switch (kind) {
    case ShellKind::Pwsh7:       return "pwsh-7";
    case ShellKind::PowerShell5: return "pwsh-5";
    case ShellKind::PosixBash:   return "gnu-bash";
    case ShellKind::Cmd:
    case ShellKind::PosixSh:     return "other";
  }
  return "other";
}

namespace {

// 从 Shell 输出文本中提取首个语义版本号（如 "PowerShell 7.4.6" -> "7.4.6"）
std::string extractFirstVersionToken(std::string_view text) {
  for (size_t i = 0; i < text.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(text[i]))) continue;
    size_t j = i;
    int dots = 0;
    while (j < text.size()) {
      const unsigned char c = static_cast<unsigned char>(text[j]);
      if (std::isdigit(c)) {
        ++j;
      } else if (c == '.' && j + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[j + 1]))) {
        ++dots;
        ++j;
      } else {
        break;
      }
    }
    if (dots >= 1) return std::string(text.substr(i, j - i));
    i = j;
  }
  return {};
}

std::string runVersionProbeSync(const ShellRuntimeInfo& info) {
  if (info.executable_path.empty()) return {};
#if defined(_WIN32)
  std::wstring cmd;
  const std::wstring exe_w = utf::utf8ToWide(info.executable_path);
  if (info.kind == ShellKind::Pwsh7) {
    cmd = L"\"" + exe_w + L"\" -NoLogo -NoProfile -NonInteractive -Version";
  } else if (info.kind == ShellKind::PowerShell5) {
    cmd = L"\"" + exe_w + L"\" -NoLogo -NoProfile -NonInteractive -Command \"$PSVersionTable.PSVersion.ToString()\"";
  } else {
    return {};
  }
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE out_r = nullptr, out_w = nullptr;
  if (!CreatePipe(&out_r, &out_w, &sa, 0)) return {};
  SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = out_w;
  si.hStdError = out_w;
  PROCESS_INFORMATION pi{};
  // 统一 ChildEnvironment：版本探测子进程同样不继承宿主敏感变量。
  std::vector<wchar_t> env_block = buildChildEnvironmentBlock({});
  const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                 env_block.data(), nullptr, &si, &pi);
  CloseHandle(out_w);
  if (!ok) {
    CloseHandle(out_r);
    return {};
  }
  std::string out;
  char buf[512];
  DWORD got = 0;
  const DWORD wait = WaitForSingleObject(pi.hProcess, 3000);
  if (wait == WAIT_TIMEOUT) {
    TerminateProcess(pi.hProcess, 1);
  }
  while (ReadFile(out_r, buf, sizeof(buf), &got, nullptr) && got > 0) {
    out.append(buf, got);
    if (out.size() >= 1024) break;
  }
  CloseHandle(out_r);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return extractFirstVersionToken(out);
#else
  if (info.kind != ShellKind::PosixBash) return {};
  std::string cmd = "\"" + info.executable_path + "\" --version 2>/dev/null";
  FILE* fp = ::popen(cmd.c_str(), "r");
  if (!fp) return {};
  char buf[256]{};
  std::string out;
  if (std::fgets(buf, sizeof(buf), fp) != nullptr) out = buf;
  ::pclose(fp);
  return extractFirstVersionToken(out);
#endif
}

}  // namespace

std::string cachedHostShellVersion() {
  static std::mutex mu;
  static std::string cached_ver;
  static std::atomic<bool> started{false};
  if (!started.exchange(true, std::memory_order_acq_rel)) {
    const ShellRuntimeInfo info = detectHostShellRuntime();
    std::thread([info]() {
      std::string ver = runVersionProbeSync(info);
      if (!ver.empty()) {
        std::scoped_lock lk(mu);
        cached_ver = std::move(ver);
      }
    }).detach();
  }
  std::scoped_lock lk(mu);
  return cached_ver;
}

std::string buildShellToolDescription(const ShellRuntimeInfo& info) {
  std::string description;
  switch (info.kind) {
    case ShellKind::Pwsh7:
      description = "Execute a command in PowerShell 7 (pwsh.exe) inside the workspace sandbox with UTF-8 pipes, "
                    "timeout_ms, optional run_in_background, and automatic timeout promotion to background job.";
      break;
    case ShellKind::PowerShell5:
      description = "Execute a command in Windows PowerShell 5.1 (powershell.exe) inside the workspace sandbox. "
                    "Note: PowerShell 5.1 does not support '&&' or '||'; chain statements with ';' and '$LASTEXITCODE'.";
      break;
    case ShellKind::Cmd:
      description = "Execute a command in Windows cmd.exe (/d /s /c) inside the workspace sandbox.";
      break;
    case ShellKind::PosixBash:
    case ShellKind::PosixSh:
      description = "Execute a shell command in " + info.display_name +
                    " inside the workspace sandbox with timeout_ms and optional run_in_background.";
      break;
  }
  if (description.empty()) description = "Execute a shell command inside the workspace sandbox.";
  return description + " Provide `description` before `command` in the arguments.";
}

std::string buildShellPromptGuidance(const ShellRuntimeInfo& info) {
  switch (info.kind) {
    case ShellKind::Pwsh7:
      return "Runs in PowerShell 7 (`pwsh.exe`, UTF-8, `-NoProfile -NonInteractive`). Write native PowerShell 7 syntax "
             "(`$env:NAME = 'val'`, `@' ... '@` here-strings, `;` or `&&`), not POSIX sh syntax. Check the `[exit code: N]` "
             "marker on every result and investigate failures before moving on. Prefer dedicated `read`, `edit`, `write`, "
             "`glob`, and `grep` tools over shell commands for file operations.";
    case ShellKind::PowerShell5:
      return "Runs in Windows PowerShell 5.1 (`powershell.exe`, UTF-8). IMPORTANT: Do NOT use `&&` or `||` operators "
             "(unsupported in PS 5.1); use `;` with `if ($LASTEXITCODE -ne 0)` instead. Prefer dedicated `read`, `edit`, "
             "`write`, `glob`, and `grep` tools over shell commands for file operations.";
    case ShellKind::Cmd:
      return "Runs in Windows `cmd.exe /d /s /c`. Use Windows cmd syntax (`set VAR=val`, `\\` paths, `&&`), not bash or PowerShell cmdlets.";
    case ShellKind::PosixBash:
    case ShellKind::PosixSh:
      return "Runs in " + info.display_name +
             ". Check the `[exit code: N]` marker on every result and investigate failures before moving on. "
             "Prefer dedicated `read`, `edit`, `write`, `glob`, and `grep` tools for file inspection and editing.";
  }
  return {};
}

#if defined(_WIN32)
std::wstring buildWindowsShellCommandLine(const ShellRuntimeInfo& info,
                                          std::string_view command_utf8,
                                          std::optional<std::filesystem::path>& out_temp_script) {
  out_temp_script.reset();
  const std::wstring exe_w = utf::utf8ToWide(info.executable_path);

  if (info.kind == ShellKind::Cmd) {
    return L"\"" + exe_w + L"\" /d /s /c \"" + utf::utf8ToWide(command_utf8) + L"\"";
  }

  // 统一为 PowerShell 7 / 5.1 注入无 BOM UTF-8 输出编码头（对齐原版 DSH，不修改 InputEncoding 避免受限控制台报错）、静默进度条与精确退出码收尾
  std::string wrapped =
      "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false); $OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"
      "$ProgressPreference = 'SilentlyContinue'\n";
  wrapped.append(command_utf8);
  wrapped.append("\nif (-not $?) { exit $(if ($LASTEXITCODE) { $LASTEXITCODE } else { 1 }) }\n");

  const std::wstring script_w = utf::utf8ToWide(wrapped);
  // 常规长度脚本直接走 UTF-16LE -EncodedCommand，彻底消除引号、$ 与多行换行符转义错误
  if (script_w.size() <= 8000) {
    const auto* raw_bytes = reinterpret_cast<const uint8_t*>(script_w.data());
    const size_t byte_len = script_w.size() * sizeof(wchar_t);
    const std::string b64 = crypto::toBase64({raw_bytes, byte_len});
    return L"\"" + exe_w +
           L"\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " +
           utf::utf8ToWide(b64);
  }

  // 超长脚本写入带 UTF-8 BOM 的临时 .ps1（兼顾 PS 5.1 无 BOM 默认按 ANSI 解析的问题）
  wchar_t temp_dir[MAX_PATH]{};
  GetTempPathW(MAX_PATH, temp_dir);
  std::filesystem::path script_file =
      std::filesystem::path(temp_dir) / utf::utf8ToWide("dsh-ps-" + crypto::randomUuidV4() + ".ps1");
  {
    std::ofstream ofs(script_file, std::ios::binary | std::ios::trunc);
    const char bom[3] = {'\xEF', '\xBB', '\xBF'};
    ofs.write(bom, 3);
    ofs.write(wrapped.data(), static_cast<std::streamsize>(wrapped.size()));
  }
  out_temp_script = script_file;
  return L"\"" + exe_w +
         L"\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
         script_file.wstring() + L"\"";
}
#endif

}  // namespace dsh::exec
