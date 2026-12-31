#include "update/update_installer.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "base/win_args.h"
#include "compat/paths.h"
#include "compat/tar_gz_archive.h"
#include "compat/zip_archive.h"
#include "exec/runtime/child_environment.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <dirent.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace dsh::update {

std::filesystem::path pathFromUtf8(std::string_view utf8) {
#if defined(_WIN32)
  return std::filesystem::path(utf::utf8ToWide(utf8));
#else
  return std::filesystem::path(std::string(utf8));
#endif
}

std::string pathToUtf8(const std::filesystem::path& p) {
#if defined(_WIN32)
  return utf::wideToUtf8(p.wstring());
#else
  return p.string();
#endif
}

namespace {

#if defined(_WIN32)
constexpr wchar_t kNsisUninstallRegSubkey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DeepSeekHarnessNative";
constexpr wchar_t kNsisUninstallerName[] = L"Uninstall DeepSeek Harness Native.exe";
constexpr wchar_t kDesktopExeName[] = L"dsh_desktop.exe";

std::wstring normalizeWinDirKey(const std::filesystem::path& dir) {
  std::error_code ec;
  std::filesystem::path p = std::filesystem::weakly_canonical(dir, ec);
  if (ec) p = dir.lexically_normal();
  std::wstring s = p.wstring();
  for (wchar_t& c : s) {
    if (c == L'/') c = L'\\';
    else if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
  }
  while (s.size() > 3 && s.back() == L'\\') s.pop_back();
  return s;
}

void clearReadOnlyAttr(const std::filesystem::path& p) noexcept {
  const auto lp = compat::toNativeLongPath(p);
  const DWORD attr = GetFileAttributesW(lp.c_str());
  if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) {
    SetFileAttributesW(lp.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
  }
}

// 重启后的宿主应用需要继承自己的 DSH_* 变量（如 DSH_HOME 自定义数据目录、DSH_UPDATE_ENABLE_DEV）。
// 只显式放行 DSH_*；其余敏感变量（*KEY* / *TOKEN* / *SECRET* / *PASSWORD*）仍由 ChildEnvironment 剥离。
exec::ChildEnvEntries hostDshChildEnv() {
  exec::ChildEnvEntries out;
#if defined(_WIN32)
  if (LPWCH block = GetEnvironmentStringsW()) {
    for (const wchar_t* p = block; *p != L'\0'; p += wcslen(p) + 1) {
      if (wcsncmp(p, L"DSH_", 4) != 0) continue;
      const std::string entry = utf::wideToUtf8(p);
      const size_t eq = entry.find('=');
      if (eq == std::string::npos || eq == 0) continue;
      out.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }
    FreeEnvironmentStringsW(block);
  }
#else
  for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
    const std::string_view entry(*e);
    if (!entry.starts_with("DSH_")) continue;
    const size_t eq = entry.find('=');
    if (eq == std::string_view::npos || eq == 0) continue;
    out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
  }
#endif
  return out;
}

bool spawnDetachedWinProcess(const std::filesystem::path& exe, const std::wstring& cmd_line) {
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  std::wstring mutable_cmd = cmd_line;
  const std::wstring exe_w = exe.wstring();
  // 统一 ChildEnvironment：更新器/重启器同样不继承宿主敏感变量。
  std::vector<wchar_t> env_block = exec::buildChildEnvironmentBlock(hostDshChildEnv());
  const BOOL ok = CreateProcessW(
      exe_w.c_str(),
      mutable_cmd.data(),
      nullptr,
      nullptr,
      FALSE,
      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT,
      env_block.data(),
      exe.parent_path().wstring().c_str(),
      &si,
      &pi);
  if (!ok) return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

bool waitWinPidExit(uint64_t pid, int timeout_ms) {
  if (pid == 0) return true;
  HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
  if (!proc) return true;
  const DWORD res = WaitForSingleObject(proc, static_cast<DWORD>(timeout_ms));
  CloseHandle(proc);
  return res == WAIT_OBJECT_0;
}
#else
constexpr char kDesktopExeName[] = "dsh_desktop";

void clearReadOnlyAttr(const std::filesystem::path&) noexcept {}

void closeInheritedFdsFrom3() noexcept {
  if (DIR* dir = ::opendir("/proc/self/fd")) {
    const int dir_fd = ::dirfd(dir);
    while (struct dirent* ent = ::readdir(dir)) {
      char* end = nullptr;
      const long fd = std::strtol(ent->d_name, &end, 10);
      if (end != ent->d_name && *end == '\0' && fd >= 3 && fd != dir_fd) {
        (void)::close(static_cast<int>(fd));
      }
    }
    ::closedir(dir);
    return;
  }
  long max_fd = ::sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 4096) max_fd = 1024;
  for (int fd = 3; fd < static_cast<int>(max_fd); ++fd) {
    (void)::close(fd);
  }
}

// POSIX 双 fork 脱离会话并清理继承 FD 与工作目录，杜绝僵尸进程与目录句柄占用
bool spawnDetachedPosixProcess(const std::filesystem::path& exe, const std::vector<std::string>& args) {
  std::vector<std::string> owned;
  owned.reserve(args.size() + 1);
  owned.push_back(exe.string());
  for (const auto& a : args) owned.push_back(a);
  std::vector<char*> argv;
  argv.reserve(owned.size() + 1);
  for (auto& s : owned) argv.push_back(s.data());
  argv.push_back(nullptr);
  const std::string cwd_dir = exe.parent_path().string();
  // 统一 ChildEnvironment：fork 前算好净化后的环境与需要移除的宿主变量名。
  const exec::ChildEnvEntries sanitized_env = exec::buildChildEnvironment(hostDshChildEnv());
  std::vector<std::string> ambient_env_names;
  for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
    const std::string_view entry(*e);
    const size_t eq = entry.find('=');
    if (eq != std::string_view::npos && eq > 0) ambient_env_names.emplace_back(entry.substr(0, eq));
  }

  const pid_t first = ::fork();
  if (first < 0) return false;
  if (first == 0) {
    (void)::setsid();
    const pid_t second = ::fork();
    if (second < 0) ::_exit(127);
    if (second > 0) ::_exit(0);

    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      (void)::dup2(devnull, STDOUT_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > 2) (void)::close(devnull);
    }
    closeInheritedFdsFrom3();
    if (!cwd_dir.empty()) (void)::chdir(cwd_dir.c_str());
    for (const auto& name : ambient_env_names) ::unsetenv(name.c_str());
    for (const auto& [k, v] : sanitized_env) ::setenv(k.c_str(), v.c_str(), 1);
    ::execv(exe.c_str(), argv.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(first, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool waitPosixPidExit(uint64_t pid, int timeout_ms) {
  if (pid == 0) return true;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
}
#endif

bool isHexSha256(std::string_view s) noexcept {
  if (s.size() != 64) return false;
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!ok) return false;
  }
  return true;
}

// 检测可执行文件是否位于 CMake 本地开发构建目录（向上检查 4 层 CMakeCache.txt）
bool isInsideCmakeBuildTree(const std::filesystem::path& exe_path) {
  std::error_code ec;
  std::filesystem::path cur = exe_path.parent_path();
  for (int depth = 0; depth < 5 && !cur.empty(); ++depth) {
    if (std::filesystem::is_regular_file(compat::toNativeLongPath(cur / "CMakeCache.txt"), ec) && !ec) {
      return true;
    }
    const auto parent = cur.parent_path();
    if (parent == cur) break;
    cur = parent;
  }
  return false;
}

// 严格校验归档内 SHA256SUMS.txt 的相对路径（阻断绝对路径、盘符、UNC 与 .. 穿越）
bool isSafeRelativeSumPath(std::string_view rel) {
  if (rel.empty() || rel.front() == '/' || rel.front() == '\\') return false;
  for (unsigned char c : rel) {
    if (c == '\0' || c == ':') return false;
  }
  const std::filesystem::path rp = pathFromUtf8(rel);
  if (rp.is_absolute() || rp.has_root_name() || rp.has_root_directory()) return false;
  for (const auto& part : rp) {
    const std::string s = pathToUtf8(part);
    if (s == "." || s == "..") return false;
  }
  return true;
}

// 若目录内存在 SHA256SUMS.txt，逐条核验归档内所有声明文件的 SHA-256
Result<void> verifyInternalSumsIfPresent(const std::filesystem::path& unpacked_dir) {
  const auto sums_path = unpacked_dir / "SHA256SUMS.txt";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(compat::toNativeLongPath(sums_path), ec) || ec) {
    return Result<void>::success();
  }
  std::ifstream ifs(compat::toNativeLongPath(sums_path), std::ios::binary);
  if (!ifs) {
    return Error::make(ErrorDomain::Io, "SUMS_READ_FAILED", "Cannot read extracted SHA256SUMS.txt");
  }
  std::string line;
  while (std::getline(ifs, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.size() < 66) continue;
    const std::string expected = line.substr(0, 64);
    if (!isHexSha256(expected)) {
      return Error::make(ErrorDomain::Format, "SUMS_INVALID_HASH", "Malformed SHA-256 entry in SHA256SUMS.txt");
    }
    std::string rel = line.substr(64);
    while (!rel.empty() && (rel.front() == ' ' || rel.front() == '\t' || rel.front() == '*')) {
      rel.erase(rel.begin());
    }
    if (rel.starts_with("./")) rel.erase(0, 2);
    if (!isSafeRelativeSumPath(rel)) {
      return Error::make(ErrorDomain::Format, "SUMS_INVALID_PATH", "Unsafe path in SHA256SUMS.txt: " + rel);
    }
    const auto fp = unpacked_dir / pathFromUtf8(rel);
    if (auto vr = verifyFileSha256(fp, expected); !vr) {
      return vr;
    }
  }
  return Result<void>::success();
}

struct SwappedFileRecord {
  std::filesystem::path target;
  std::filesystem::path backup;
  bool had_original = false;
};

// 回滚单个文件：移走新文件后把备份恢复回目标；返回是否完整恢复，失败时保留备份供下次恢复。
bool rollbackSingleFile(const SwappedFileRecord& rec) {
  std::error_code ec;
  clearReadOnlyAttr(rec.target);
  for (int attempt = 0; attempt < 10; ++attempt) {
    ec.clear();
    std::filesystem::remove(compat::toNativeLongPath(rec.target), ec);
    if (!ec) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (ec) return false;
  if (!rec.had_original) return true;
  clearReadOnlyAttr(rec.backup);
  for (int attempt = 0; attempt < 10; ++attempt) {
    ec.clear();
    std::filesystem::rename(compat::toNativeLongPath(rec.backup), compat::toNativeLongPath(rec.target), ec);
    if (!ec) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

// 便携版/Linux 原生自替换执行体：备份旧文件 -> 写入新文件 -> 失败完整回滚 -> 成功拉起新版本
int executePortableSelfUpdate(uint64_t wait_pid,
                              const std::filesystem::path& source_dir,
                              const std::filesystem::path& target_dir,
                              const std::filesystem::path& error_file,
                              const std::string& version,
                              bool relaunch) {
#if defined(_WIN32)
  waitWinPidExit(wait_pid, 20'000);
#else
  waitPosixPidExit(wait_pid, 20'000);
#endif

  std::error_code ec;
  const auto canon_src = std::filesystem::weakly_canonical(source_dir, ec);
  ec.clear();
  const auto canon_dst = std::filesystem::weakly_canonical(target_dir, ec);
  if (!canon_src.empty() && canon_src == canon_dst) {
    writeInstallFailureRecord(error_file, version, "INVALID_TARGET",
                              "Update source and target directories must differ", target_dir);
    return 1;
  }

  std::vector<std::filesystem::path> rel_files;
  ec.clear();
  for (const auto& entry : std::filesystem::recursive_directory_iterator(compat::toNativeLongPath(source_dir), ec)) {
    if (ec) break;
    if (!entry.is_regular_file(ec) || ec) continue;
    const auto rel = std::filesystem::relative(entry.path(), compat::toNativeLongPath(source_dir), ec);
    if (!ec && !rel.empty()) rel_files.push_back(rel);
  }
  if (ec || rel_files.empty()) {
    writeInstallFailureRecord(error_file, version, "SOURCE_EMPTY", "Staged update payload is empty", source_dir);
    if (relaunch) {
      const auto fallback_exe = target_dir / kDesktopExeName;
#if defined(_WIN32)
      spawnDetachedWinProcess(fallback_exe, dsh::quoteWinArg(fallback_exe.wstring()));
#else
      spawnDetachedPosixProcess(fallback_exe, {});
#endif
    }
    return 1;
  }

  std::vector<SwappedFileRecord> applied;
  std::string fail_code;
  std::string fail_msg;
  std::filesystem::path fail_path;

  for (const auto& rel : rel_files) {
    const auto src = source_dir / rel;
    const auto dst = target_dir / rel;
    auto bak = dst;
    bak += ".dsh-upd-bak";

    std::filesystem::create_directories(compat::toNativeLongPath(dst.parent_path()), ec);
    if (ec) {
      fail_code = "MKDIR_FAILED";
      fail_msg = ec.message();
      fail_path = dst;
      break;
    }

    SwappedFileRecord rec;
    rec.target = dst;
    rec.backup = bak;
    // 上次更新回滚失败可能遗留备份：先把它恢复回目标，绝不删除仅存的原始文件。
    {
      std::error_code bak_ec;
      const auto bak_st = std::filesystem::symlink_status(compat::toNativeLongPath(bak), bak_ec);
      if (!bak_ec && std::filesystem::exists(bak_st)) {
        rec.had_original = true;
        if (!rollbackSingleFile(rec)) {
          fail_code = "STALE_BACKUP_RESTORE_FAILED";
          fail_msg = "Failed to restore stale update backup " + pathToUtf8(bak);
          fail_path = dst;
          break;
        }
      }
    }
    const auto dst_st = std::filesystem::symlink_status(compat::toNativeLongPath(dst), ec);
    rec.had_original = !ec && std::filesystem::exists(dst_st);

    if (rec.had_original) {
      clearReadOnlyAttr(bak);
      clearReadOnlyAttr(dst);
      ec.clear();
      // Windows 杀软/索引器可能在进程退出瞬间短时持锁，重试最多 3 秒
      bool renamed = false;
      for (int attempt = 0; attempt < 30; ++attempt) {
        std::filesystem::rename(compat::toNativeLongPath(dst), compat::toNativeLongPath(bak), ec);
        if (!ec) {
          renamed = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!renamed) {
        fail_code = "TARGET_BUSY";
        fail_msg = "Target file is locked or in use: " + ec.message();
        fail_path = dst;
        break;
      }
    }

    ec.clear();
    std::filesystem::copy_file(compat::toNativeLongPath(src), compat::toNativeLongPath(dst),
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      fail_code = "COPY_FAILED";
      fail_msg = ec.message();
      fail_path = dst;
      if (!rollbackSingleFile(rec)) {
        fail_msg += "; rollback failed for " + pathToUtf8(dst);
        if (rec.had_original) fail_msg += " (original preserved at " + pathToUtf8(bak) + ")";
      }
      break;
    }

#if !defined(_WIN32)
    struct stat st{};
    if (::stat(src.c_str(), &st) == 0) {
      (void)::chmod(dst.c_str(), st.st_mode & 0777);
    }
#endif
    applied.push_back(std::move(rec));
  }

  if (!fail_code.empty()) {
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
      if (!rollbackSingleFile(*it)) {
        fail_msg += "; rollback failed for " + pathToUtf8(it->target);
        if (it->had_original) fail_msg += " (original preserved at " + pathToUtf8(it->backup) + ")";
      }
    }
    writeInstallFailureRecord(error_file, version, fail_code, fail_msg, fail_path);
    if (relaunch) {
      const auto orig_exe = target_dir / kDesktopExeName;
#if defined(_WIN32)
      spawnDetachedWinProcess(orig_exe, dsh::quoteWinArg(orig_exe.wstring()));
#else
      spawnDetachedPosixProcess(orig_exe, {});
#endif
    }
    return 2;
  }

  for (const auto& rec : applied) {
    if (rec.had_original) {
      clearReadOnlyAttr(rec.backup);
      std::error_code rm_ec;
      std::filesystem::remove(compat::toNativeLongPath(rec.backup), rm_ec);
    }
  }
  if (!error_file.empty()) {
    std::error_code rm_ec;
    std::filesystem::remove(compat::toNativeLongPath(error_file), rm_ec);
  }
  if (relaunch) {
    const auto new_exe = target_dir / kDesktopExeName;
#if defined(_WIN32)
    spawnDetachedWinProcess(new_exe, dsh::quoteWinArg(new_exe.wstring()));
#else
    spawnDetachedPosixProcess(new_exe, {});
#endif
  }
  return 0;
}

}  // namespace

void writeInstallFailureRecord(const std::filesystem::path& error_file,
                               std::string_view version,
                               std::string_view code,
                               std::string_view message,
                               const std::filesystem::path& target_path) {
  if (error_file.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(error_file.parent_path()), ec);
  nlohmann::json j = nlohmann::json::object();
  j["version"] = version;
  j["code"] = code;
  j["message"] = message;
  j["path"] = pathToUtf8(target_path);
  std::ofstream ofs(compat::toNativeLongPath(error_file), std::ios::binary | std::ios::trunc);
  if (ofs) {
    const std::string s = j.dump(2);
    ofs.write(s.data(), static_cast<std::streamsize>(s.size()));
    ofs.flush();
  }
}

std::filesystem::path currentExecutablePath() {
#if defined(_WIN32)
  std::wstring buf(MAX_PATH, L'\0');
  while (true) {
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0) return {};
    if (len < buf.size() - 1) {
      buf.resize(len);
      return std::filesystem::path(buf);
    }
    if (buf.size() >= 32768) return {};
    buf.resize(buf.size() * 2);
  }
#else
  char buf[4096]{};
  const ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len <= 0) return {};
  buf[len] = '\0';
  return std::filesystem::path(buf);
#endif
}

UpdateInstallMode detectInstallMode(const std::filesystem::path& exe_path) {
  if (exe_path.empty() || isInsideCmakeBuildTree(exe_path)) {
    return UpdateInstallMode::DevBuild;
  }
#if defined(_WIN32)
  const auto exe_dir = exe_path.parent_path();
  std::error_code ec;
  if (std::filesystem::is_regular_file(compat::toNativeLongPath(exe_dir / kNsisUninstallerName), ec) && !ec) {
    return UpdateInstallMode::WindowsNsis;
  }
  HKEY hk = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kNsisUninstallRegSubkey, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
    DWORD type = 0;
    DWORD bytes = 0;
    if (RegQueryValueExW(hk, L"InstallLocation", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t)) {
      std::wstring val(bytes / sizeof(wchar_t), L'\0');
      if (RegQueryValueExW(hk, L"InstallLocation", nullptr, &type,
                           reinterpret_cast<LPBYTE>(val.data()), &bytes) == ERROR_SUCCESS) {
        while (!val.empty() && val.back() == L'\0') val.pop_back();
        if (!val.empty() && normalizeWinDirKey(exe_dir) == normalizeWinDirKey(std::filesystem::path(val))) {
          RegCloseKey(hk);
          return UpdateInstallMode::WindowsNsis;
        }
      }
    }
    RegCloseKey(hk);
  }
  return UpdateInstallMode::WindowsPortable;
#else
  return UpdateInstallMode::LinuxTarGz;
#endif
}

std::filesystem::path currentInstallationDirectory() {
#if defined(_WIN32)
  // 安装版由桌面入口显式传入（与上游同名环境变量），隔离验证可据此注入；开发构建默认不启用守卫。
  if (const char* explicit_dir = std::getenv("DSH_DESKTOP_INSTALLATION_DIRECTORY"); explicit_dir && *explicit_dir)
    return pathFromUtf8(explicit_dir);
  const auto exe = currentExecutablePath();
  if (exe.empty() || detectInstallMode(exe) == UpdateInstallMode::DevBuild) return {};
  return exe.parent_path();
#else
  return {};
#endif
}

Result<std::string> computeFileSha256(const std::filesystem::path& file_path) {
  std::ifstream ifs(compat::toNativeLongPath(file_path), std::ios::binary);
  if (!ifs) {
    return Error::make(ErrorDomain::Io, "SHA256_OPEN_FAILED",
                       "Cannot open file for SHA-256 verification: " + pathToUtf8(file_path));
  }
  crypto::Sha256 hasher;
  std::array<char, 65536> buf{};
  while (ifs) {
    ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const auto got = ifs.gcount();
    if (got > 0) hasher.update(buf.data(), static_cast<size_t>(got));
  }
  if (ifs.bad()) {
    return Error::make(ErrorDomain::Io, "SHA256_READ_FAILED", "I/O error while reading file for SHA-256");
  }
  const auto digest = hasher.finalize();
  return crypto::toHexLower(digest);
}

Result<void> verifyFileSha256(const std::filesystem::path& file_path, std::string_view expected_sha256) {
  auto actual = computeFileSha256(file_path);
  if (!actual) return actual.error();
  std::string exp_low(expected_sha256);
  for (char& c : exp_low) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (!crypto::constantTimeEquals(actual.value(), exp_low)) {
    return Error::make(ErrorDomain::Format, "SHA256_MISMATCH",
                       "SHA-256 mismatch for " + pathToUtf8(file_path.filename()) +
                           " (expected " + exp_low + ", actual " + actual.value() + ")");
  }
  return Result<void>::success();
}

Result<std::filesystem::path> preparePortablePayload(const std::filesystem::path& archive_path,
                                                     const std::filesystem::path& unpacked_dir,
                                                     UpdateInstallMode mode) {
  std::error_code ec;
  std::filesystem::remove_all(compat::toNativeLongPath(unpacked_dir), ec);
  ec.clear();
  std::filesystem::create_directories(compat::toNativeLongPath(unpacked_dir), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "UNPACK_DIR_FAILED",
                       "Cannot create staging unpack directory: " + ec.message());
  }

  if (mode == UpdateInstallMode::WindowsPortable) {
    compat::ZipLimits limits;
    limits.max_entries = 512;
    limits.max_single_bytes = 256ULL * 1024ULL * 1024ULL;
    limits.max_total_bytes = 512ULL * 1024ULL * 1024ULL;
    limits.max_archive_bytes = 256ULL * 1024ULL * 1024ULL;
    if (auto zr = compat::extractZipToDirectory(archive_path, unpacked_dir, limits); !zr) {
      return zr.error();
    }
  } else if (mode == UpdateInstallMode::LinuxTarGz) {
    compat::TarGzExtractOptions opts;
    opts.max_entries = 512;
    opts.max_total_bytes = 512ULL * 1024ULL * 1024ULL;
    opts.max_stream_bytes = 512ULL * 1024ULL * 1024ULL;
    opts.strip_single_top_dir = false;
    auto tr = compat::TarGzArchive::extractFiltered(archive_path, unpacked_dir, opts);
    if (!tr) return tr.error();
  } else {
    return Error::make(ErrorDomain::Internal, "UNSUPPORTED_PORTABLE_MODE", "Mode does not require archive unpack");
  }

  // 若压缩包内包裹了唯一一层顶层目录，定位到真正包含 dsh_desktop 的根目录
  std::filesystem::path payload_root = unpacked_dir;
  if (!std::filesystem::is_regular_file(compat::toNativeLongPath(payload_root / kDesktopExeName), ec)) {
    std::vector<std::filesystem::path> subdirs;
    for (const auto& e : std::filesystem::directory_iterator(compat::toNativeLongPath(unpacked_dir), ec)) {
      if (e.is_directory(ec)) subdirs.push_back(e.path());
    }
    if (subdirs.size() == 1 &&
        std::filesystem::is_regular_file(compat::toNativeLongPath(subdirs.front() / kDesktopExeName), ec)) {
      payload_root = subdirs.front();
    }
  }

  const auto desktop_exe = payload_root / kDesktopExeName;
  if (!std::filesystem::is_regular_file(compat::toNativeLongPath(desktop_exe), ec) || ec) {
    return Error::make(ErrorDomain::Format, "PAYLOAD_EXE_MISSING",
                       "Extracted update archive does not contain " + pathToUtf8(std::filesystem::path(kDesktopExeName)));
  }

  if (auto sr = verifyInternalSumsIfPresent(payload_root); !sr) {
    return sr.error();
  }

#if !defined(_WIN32)
  for (const char* bin_name : {"dsh_desktop", "dsh_cli"}) {
    const auto bp = payload_root / bin_name;
    if (std::filesystem::is_regular_file(bp, ec) && !ec) {
      (void)::chmod(bp.c_str(), 0755);
    }
  }
#endif
  return desktop_exe;
}

Result<void> launchUpdateHandoff(const PendingUpdateHandoff& handoff) {
  if (handoff.mode == UpdateInstallMode::DevBuild) {
    return Error::make(ErrorDomain::Internal, "DEV_BUILD_UPDATE_DISABLED",
                       "Self-update installation is disabled for local development builds");
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(compat::toNativeLongPath(handoff.installer_exe), ec) || ec) {
    return Error::make(ErrorDomain::Io, "INSTALLER_MISSING", "Prepared update executable is missing");
  }

#if defined(_WIN32)
  const DWORD pid = GetCurrentProcessId();
  std::wstring cmd;
  if (handoff.mode == UpdateInstallMode::WindowsNsis) {
    // NSIS 约定：/D= 必须位于命令行末尾且不可加引号（即使路径含空格）
    cmd = dsh::quoteWinArg(handoff.installer_exe.wstring()) + L" /S /WAITPID=" + std::to_wstring(pid);
    if (handoff.relaunch) cmd += L" /RELAUNCH";
    if (!handoff.target_dir.empty()) {
      cmd += L" /D=" + handoff.target_dir.wstring();
    }
  } else {
    cmd = dsh::quoteWinArg(handoff.installer_exe.wstring()) + L" --apply-portable-update --wait-pid " +
          std::to_wstring(pid) + L" --target-dir " + dsh::quoteWinArg(handoff.target_dir.wstring()) +
          L" --version " + dsh::quoteWinArg(utf::utf8ToWide(handoff.version));
    if (!handoff.error_file.empty()) {
      cmd += L" --error-file " + dsh::quoteWinArg(handoff.error_file.wstring());
    }
    if (handoff.relaunch) cmd += L" --relaunch";
  }
  if (!spawnDetachedWinProcess(handoff.installer_exe, cmd)) {
    return Error::make(ErrorDomain::Io, "INSTALLER_LAUNCH_FAILED",
                       "CreateProcessW failed with error " + std::to_string(GetLastError()));
  }
  return Result<void>::success();
#else
  const pid_t pid = ::getpid();
  std::vector<std::string> args = {
      "--apply-portable-update",
      "--wait-pid", std::to_string(pid),
      "--target-dir", handoff.target_dir.string(),
      "--version", handoff.version,
  };
  if (!handoff.error_file.empty()) {
    args.push_back("--error-file");
    args.push_back(handoff.error_file.string());
  }
  if (handoff.relaunch) args.push_back("--relaunch");
  if (!spawnDetachedPosixProcess(handoff.installer_exe, args)) {
    return Error::make(ErrorDomain::Io, "INSTALLER_LAUNCH_FAILED", "Failed to spawn portable updater process");
  }
  return Result<void>::success();
#endif
}

std::optional<int> tryRunPortableSelfUpdateFromArgs(int argc, char** argv) {
  bool active = false;
  uint64_t wait_pid = 0;
  std::filesystem::path target_dir;
  std::filesystem::path error_file;
  std::string version;
  bool relaunch = false;

#if defined(_WIN32)
  (void)argc;
  (void)argv;
  // Windows 直接读取原生 UTF-16 命令行，避免 ACP 编码破坏中文用户名或非 ASCII 安装路径
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (wargv) {
    for (int i = 1; i < wargc; ++i) {
      const std::wstring_view arg = wargv[i];
      if (arg == L"--apply-portable-update") {
        active = true;
      } else if (arg == L"--wait-pid" && i + 1 < wargc) {
        wait_pid = std::wcstoull(wargv[++i], nullptr, 10);
      } else if (arg == L"--target-dir" && i + 1 < wargc) {
        target_dir = std::filesystem::path(wargv[++i]);
      } else if (arg == L"--error-file" && i + 1 < wargc) {
        error_file = std::filesystem::path(wargv[++i]);
      } else if (arg == L"--version" && i + 1 < wargc) {
        version = utf::wideToUtf8(wargv[++i]);
      } else if (arg == L"--relaunch") {
        relaunch = true;
      }
    }
    LocalFree(wargv);
  }
#else
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--apply-portable-update") {
      active = true;
    } else if (arg == "--wait-pid" && i + 1 < argc) {
      wait_pid = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--target-dir" && i + 1 < argc) {
      target_dir = pathFromUtf8(argv[++i]);
    } else if (arg == "--error-file" && i + 1 < argc) {
      error_file = pathFromUtf8(argv[++i]);
    } else if (arg == "--version" && i + 1 < argc) {
      version = argv[++i];
    } else if (arg == "--relaunch") {
      relaunch = true;
    }
  }
#endif

  if (!active) return std::nullopt;
  const auto self_exe = currentExecutablePath();
  if (self_exe.empty() || target_dir.empty()) {
    return 1;
  }
  return executePortableSelfUpdate(wait_pid, self_exe.parent_path(), target_dir, error_file, version, relaunch);
}

void cleanupStaleStagingDirs(const std::filesystem::path& updates_root, std::string_view current_version) {
  const auto cur = parseSemVer(current_version);
  const auto staging = updates_root / "staging";
  std::error_code ec;
  if (!std::filesystem::is_directory(compat::toNativeLongPath(staging), ec) || ec) return;
  for (const auto& entry : std::filesystem::directory_iterator(compat::toNativeLongPath(staging), ec)) {
    if (ec) break;
    if (!entry.is_directory(ec) || ec) continue;
    const std::string name = pathToUtf8(entry.path().filename());
    const auto ver = parseSemVer(name);
    if (!ver || (cur && compareSemVer(*ver, *cur) <= 0)) {
      std::error_code rm_ec;
      std::filesystem::remove_all(compat::toNativeLongPath(entry.path()), rm_ec);
    }
  }
}

Result<void> discardAllStagedUpdates(const std::filesystem::path& updates_root) {
  const auto staging = updates_root / "staging";
  std::error_code ec;
  if (!std::filesystem::exists(compat::toNativeLongPath(staging), ec)) {
    return Result<void>::success();
  }
  std::filesystem::remove_all(compat::toNativeLongPath(staging), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "STAGING_CLEANUP_FAILED",
                       "Could not remove previous staged update: " + ec.message());
  }
  return Result<void>::success();
}

std::optional<LastInstallError> consumeLastInstallError(const std::filesystem::path& updates_root) {
  const auto err_path = updates_root / "last_install_error.json";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(compat::toNativeLongPath(err_path), ec) || ec) {
    return std::nullopt;
  }
  std::optional<LastInstallError> out;
  {
    std::ifstream ifs(compat::toNativeLongPath(err_path), std::ios::binary);
    if (ifs) {
      try {
        const auto j = nlohmann::json::parse(ifs);
        if (j.is_object()) {
          LastInstallError err;
          if (auto it = j.find("version"); it != j.end() && it->is_string()) err.version = it->get<std::string>();
          if (auto it = j.find("code"); it != j.end() && it->is_string()) err.code = it->get<std::string>();
          if (auto it = j.find("message"); it != j.end() && it->is_string()) err.message = it->get<std::string>();
          if (auto it = j.find("path"); it != j.end() && it->is_string()) err.path = it->get<std::string>();
          out = std::move(err);
        }
      } catch (...) {
      }
    }
  }
  std::filesystem::remove(compat::toNativeLongPath(err_path), ec);
  return out;
}

}  // namespace dsh::update
