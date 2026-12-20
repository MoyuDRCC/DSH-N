#include "exec/runtime/sandbox_runner.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "exec/runtime/child_environment.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/shell_probe.h"
#include "exec/runtime/win_managed_process.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace dsh::exec {

namespace {

// 写能力掩码：授予写入、删除与子项删除，但剔除 WRITE_DAC / WRITE_OWNER 防止子进程篡改目录 ACL 逃逸
inline constexpr DWORD kGrantMask =
    (FILE_GENERIC_WRITE | DELETE | FILE_DELETE_CHILD) & ~STANDARD_RIGHTS_WRITE;
inline constexpr DWORD kInheritSubTree = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
inline constexpr uint32_t kSubAuthMod = (1u << 30) - 1u;

std::atomic<uint64_t> g_grant_exact_skips{0};
std::atomic<uint64_t> g_grant_acl_applies{0};

std::mutex& sharedDirLeaseMutex() {
  static std::mutex mu;
  return mu;
}

std::unordered_map<std::wstring, size_t>& sharedDirLeaseCounts() {
  static std::unordered_map<std::wstring, size_t> counts;
  return counts;
}

std::wstring normalizeSharedDirKey(const std::filesystem::path& dir) {
  std::wstring key = dir.lexically_normal().wstring();
  std::transform(key.begin(), key.end(), key.begin(), [](wchar_t ch) {
    return static_cast<wchar_t>(std::towlower(ch));
  });
  return key;
}

uint32_t readLe32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

std::wstring canonicalizeDirWide(const std::filesystem::path& p) {
  std::error_code ec;
  auto canon = std::filesystem::weakly_canonical(p, ec);
  if (ec || canon.empty()) canon = p.lexically_normal();
  std::wstring w = canon.wstring();
  while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) {
    w.pop_back();
  }
  return w;
}

// 目录路径按不区分大小写归一（去尾分隔符），用于判断只读子路径与可写授权目录是否重叠。
std::wstring foldDirKeyForContainment(const std::wstring& path) {
  std::wstring key = std::filesystem::path(path).lexically_normal().wstring();
  while (key.size() > 1 && (key.back() == L'\\' || key.back() == L'/')) key.pop_back();
  for (wchar_t& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
  return key;
}

bool isSameOrNestedDir(const std::wstring& ancestor, const std::wstring& candidate) {
  const std::wstring a = foldDirKeyForContainment(ancestor);
  const std::wstring c = foldDirKeyForContainment(candidate);
  if (a.empty() || c.empty()) return false;
  if (a == c) return true;
  if (c.size() <= a.size() || c.compare(0, a.size(), a) != 0) return false;
  const wchar_t boundary = a.back();
  return boundary == L'\\' || boundary == L'/' || c[a.size()] == L'\\' || c[a.size()] == L'/';
}

// 确定性工作区写 SID（S-1-4-x-y）：同一规范化工作区路径跨会话/重启复用同一 SID
std::wstring deriveWorkspaceWriteSid(std::string_view canonical_ws_utf8) {
  const auto digest = crypto::sha256(canonical_ws_utf8);
  const uint32_t first = (readLe32(digest.data()) % kSubAuthMod) + 1u;
  const uint32_t second = (readLe32(digest.data() + 4) % kSubAuthMod) + 1u;
  return L"S-1-4-" + std::to_wstring(first) + L"-" + std::to_wstring(second);
}

// 会话私有临时目录写 SID（S-1-4-x-y-1）：第三子授权域隔离，防止兄弟会话互写临时目录
std::wstring deriveTempWriteSid(std::string_view canonical_temp_utf8) {
  crypto::Sha256 h;
  h.update(std::string_view("temp\0", 5));
  h.update(canonical_temp_utf8);
  const auto digest = h.finalize();
  const uint32_t first = (readLe32(digest.data()) % kSubAuthMod) + 1u;
  const uint32_t second = (readLe32(digest.data() + 4) % kSubAuthMod) + 1u;
  return L"S-1-4-" + std::to_wstring(first) + L"-" + std::to_wstring(second) + L"-1";
}

struct LocalFreeGuard {
  HLOCAL ptr = nullptr;
  ~LocalFreeGuard() {
    if (ptr != nullptr) LocalFree(ptr);
  }
  LocalFreeGuard() = default;
  explicit LocalFreeGuard(HLOCAL p) : ptr(p) {}
  LocalFreeGuard(const LocalFreeGuard&) = delete;
  LocalFreeGuard& operator=(const LocalFreeGuard&) = delete;
};

// 每路径独占 LockFileEx 序列化锁：防止并发沙箱实例修改同一目录 ACL 时互相覆盖
class PathAclLock {
public:
  static Result<PathAclLock> acquire(const std::wstring& dir_path, std::stop_token stop = {}) {
    wchar_t temp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_dir);
    std::filesystem::path lock_root = std::filesystem::path(temp_dir) / L"dsh-acl-locks";
    std::error_code ec;
    std::filesystem::create_directories(lock_root, ec);

    std::string lower_utf8 = utf::wideToUtf8(dir_path);
    for (char& c : lower_utf8) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    const std::string tag = crypto::sha256Hex(lower_utf8).substr(0, 16);
    const auto lock_file = lock_root / utf::utf8ToWide(tag + ".lock");

    HANDLE h = CreateFileW(lock_file.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      return Error::make(ErrorDomain::Sandbox, "ACL_LOCK_OPEN_FAILED",
                         "Failed to open per-path ACL lock file");
    }
    // 非阻塞轮询获取跨进程路径 ACL 锁（25ms 步进、上限 10s），支持 stop_token 立即取消防卡死
    OVERLAPPED ov{};
    const auto lock_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool locked = false;
    while (true) {
      if (stop.stop_requested()) {
        CloseHandle(h);
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "ACL lock acquisition cancelled");
      }
      if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        locked = true;
        break;
      }
      const DWORD err = GetLastError();
      if (err != ERROR_LOCK_VIOLATION) {
        CloseHandle(h);
        return Error::make(ErrorDomain::Sandbox, "ACL_LOCK_FAILED",
                           "LockFileEx failed on per-path ACL lock (win32=" + std::to_string(err) + ")");
      }
      if (std::chrono::steady_clock::now() >= lock_deadline) {
        CloseHandle(h);
        return Error::make(ErrorDomain::Sandbox, "ACL_LOCK_TIMEOUT",
                           "Timed out waiting for per-path ACL lock");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    (void)locked;
    PathAclLock lk;
    lk.handle_ = h;
    return lk;
  }

  PathAclLock() = default;
  ~PathAclLock() { release(); }
  PathAclLock(const PathAclLock&) = delete;
  PathAclLock& operator=(const PathAclLock&) = delete;
  PathAclLock(PathAclLock&& o) noexcept : handle_(o.handle_) { o.handle_ = INVALID_HANDLE_VALUE; }
  PathAclLock& operator=(PathAclLock&& o) noexcept {
    if (this != &o) {
      release();
      handle_ = o.handle_;
      o.handle_ = INVALID_HANDLE_VALUE;
    }
    return *this;
  }

  void release() noexcept {
    if (handle_ != INVALID_HANDLE_VALUE) {
      OVERLAPPED ov{};
      UnlockFileEx(handle_, 0, 1, 0, &ov);
      CloseHandle(handle_);
      handle_ = INVALID_HANDLE_VALUE;
    }
  }

private:
  HANDLE handle_ = INVALID_HANDLE_VALUE;
};

EXPLICIT_ACCESS_W makeExplicitSidAccess(PSID sid, ACCESS_MODE mode, DWORD permissions, DWORD inheritance) noexcept {
  EXPLICIT_ACCESS_W ea{};
  ea.grfAccessPermissions = permissions;
  ea.grfAccessMode = mode;
  ea.grfInheritance = inheritance;
  ea.Trustee.pMultipleTrustee = nullptr;
  ea.Trustee.MultipleTrusteeOperation = NO_MULTIPLE_TRUSTEE;
  ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  ea.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
  ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
  return ea;
}

bool hasExactAceEntry(PACL acl, BYTE ace_type, BYTE ace_flags, DWORD mask, PSID target_sid) noexcept {
  if (acl == nullptr || target_sid == nullptr) return false;
  ACL_SIZE_INFORMATION info{};
  if (!GetAclInformation(acl, &info, sizeof(info), AclSizeInformation)) return false;
  for (DWORD i = 0; i < info.AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(acl, i, &raw) || raw == nullptr) continue;
    const auto* hdr = static_cast<const ACE_HEADER*>(raw);
    if (hdr->AceType != ace_type || hdr->AceFlags != ace_flags) continue;
    // ACCESS_ALLOWED_ACE、ACCESS_DENIED_ACE 与 SYSTEM_MANDATORY_LABEL_ACE 共享 Header + Mask + SidStart 内存布局
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Mask == mask && EqualSid(const_cast<DWORD*>(&ace->SidStart), target_sid)) {
      return true;
    }
  }
  return false;
}

bool hasForeignCapabilityGrant(PACL dacl, PSID revoked_sid) noexcept {
  if (dacl == nullptr) return false;
  ACL_SIZE_INFORMATION info{};
  if (!GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) return false;
  for (DWORD i = 0; i < info.AceCount; ++i) {
    void* raw = nullptr;
    if (!GetAce(dacl, i, &raw) || raw == nullptr) continue;
    const auto* hdr = static_cast<const ACE_HEADER*>(raw);
    if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
    if (ace->Mask == kGrantMask && !EqualSid(const_cast<DWORD*>(&ace->SidStart), revoked_sid)) {
      return true;
    }
  }
  return false;
}

// 幂等三合一目录授权：
// 1) Capability SID 写授权 (kGrantMask, OI|CI)
// 2) Everyone 容器级 DENY FILE_DELETE_CHILD (CI) 防越界通过父目录权限删除只读对象
// 3) SACL Low Mandatory Label (SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, OI|CI) 放行低完整性令牌写入
Result<void> grantWriteDirectory(const std::wstring& dir_path,
                                 PSID capability_sid,
                                 PSID low_label_sid,
                                 PSID world_sid,
                                 std::stop_token stop = {}) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "Sandbox ACL grant cancelled");
  }
  auto lk = PathAclLock::acquire(dir_path, stop);
  if (!lk) return lk.error();

  PACL old_dacl = nullptr;
  PACL label_acl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  DWORD rc = GetNamedSecurityInfoW(
      dir_path.c_str(), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
      nullptr, nullptr, &old_dacl, &label_acl, &sd);
  if (rc != ERROR_SUCCESS) {
    return Error::make(ErrorDomain::Sandbox, "ACL_READ_FAILED",
                       "GetNamedSecurityInfoW failed (win32=" + std::to_string(rc) + ")");
  }
  LocalFreeGuard sd_guard(sd);

  if (hasExactAceEntry(old_dacl, ACCESS_ALLOWED_ACE_TYPE, kInheritSubTree, kGrantMask, capability_sid) &&
      hasExactAceEntry(old_dacl, ACCESS_DENIED_ACE_TYPE, CONTAINER_INHERIT_ACE, FILE_DELETE_CHILD, world_sid) &&
      hasExactAceEntry(label_acl, SYSTEM_MANDATORY_LABEL_ACE_TYPE, kInheritSubTree,
                       SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, low_label_sid)) {
    g_grant_exact_skips.fetch_add(1, std::memory_order_relaxed);
    return Result<void>::success();
  }

  const DWORD low_sid_len = GetLengthSid(low_label_sid);
  const DWORD sacl_bytes = static_cast<DWORD>(sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) - sizeof(DWORD) + low_sid_len);
  PACL new_sacl = static_cast<PACL>(LocalAlloc(LPTR, sacl_bytes));
  if (!new_sacl) {
    return Error::make(ErrorDomain::Sandbox, "SACL_ALLOC_FAILED", "LocalAlloc for Low label ACL failed");
  }
  LocalFreeGuard sacl_guard(new_sacl);
  if (!InitializeAcl(new_sacl, sacl_bytes, ACL_REVISION) ||
      !AddMandatoryAce(new_sacl, ACL_REVISION, kInheritSubTree,
                       SYSTEM_MANDATORY_LABEL_NO_WRITE_UP, low_label_sid)) {
    return Error::make(ErrorDomain::Sandbox, "SACL_INIT_FAILED",
                       "AddMandatoryAce failed (win32=" + std::to_string(GetLastError()) + ")");
  }

  EXPLICIT_ACCESS_W entries[2] = {
      makeExplicitSidAccess(world_sid, DENY_ACCESS, FILE_DELETE_CHILD, CONTAINER_INHERIT_ACE),
      makeExplicitSidAccess(capability_sid, GRANT_ACCESS, kGrantMask, kInheritSubTree),
  };
  PACL new_dacl = nullptr;
  rc = SetEntriesInAclW(2, entries, old_dacl, &new_dacl);
  if (rc != ERROR_SUCCESS || new_dacl == nullptr) {
    return Error::make(ErrorDomain::Sandbox, "DACL_MERGE_FAILED",
                       "SetEntriesInAclW failed (win32=" + std::to_string(rc) + ")");
  }
  LocalFreeGuard dacl_guard(new_dacl);

  // 合并完成后即可释放原描述符，单次调用原子提交 DACL 与 Low Mandatory Label
  LocalFree(sd_guard.ptr);
  sd_guard.ptr = nullptr;

  rc = SetNamedSecurityInfoW(
      const_cast<LPWSTR>(dir_path.c_str()), SE_FILE_OBJECT,
      DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
      nullptr, nullptr, new_dacl, new_sacl);
  if (rc != ERROR_SUCCESS) {
    return Error::make(ErrorDomain::Sandbox, "ACL_APPLY_FAILED",
                       "SetNamedSecurityInfoW failed (win32=" + std::to_string(rc) + ")");
  }
  g_grant_acl_applies.fetch_add(1, std::memory_order_relaxed);
  DSH_LOG_DEBUG("sandbox", "Applied Low+Capability ACL on " + utf::wideToUtf8(dir_path));
  return Result<void>::success();
}

void revokeWriteDirectoryBestEffort(const std::wstring& dir_path, PSID capability_sid) noexcept {
  auto lk = PathAclLock::acquire(dir_path);
  if (!lk) return;

  PACL old_dacl = nullptr;
  PACL label_acl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (GetNamedSecurityInfoW(dir_path.c_str(), SE_FILE_OBJECT,
                            DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
                            nullptr, nullptr, &old_dacl, &label_acl, &sd) != ERROR_SUCCESS) {
    return;
  }
  LocalFreeGuard sd_guard(sd);
  if (old_dacl == nullptr) return;

  const bool keep_label = hasForeignCapabilityGrant(old_dacl, capability_sid);
  EXPLICIT_ACCESS_W entry = makeExplicitSidAccess(capability_sid, REVOKE_ACCESS, 0, 0);
  PACL new_dacl = nullptr;
  if (SetEntriesInAclW(1, &entry, old_dacl, &new_dacl) != ERROR_SUCCESS || new_dacl == nullptr) {
    return;
  }
  LocalFreeGuard dacl_guard(new_dacl);
  LocalFree(sd_guard.ptr);
  sd_guard.ptr = nullptr;

  const SECURITY_INFORMATION flags = keep_label
                                         ? DACL_SECURITY_INFORMATION
                                         : (DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION);
  SetNamedSecurityInfoW(const_cast<LPWSTR>(dir_path.c_str()), SE_FILE_OBJECT,
                        flags, nullptr, nullptr, new_dacl, nullptr);
}

// 构造受限沙箱主令牌：
// - DisableSidCount = 0（保留正常读取权限）
// - WRITE_RESTRICTED 限制集：ReadOnly 为 [LogonSid, Everyone]，WorkspaceWrite 为 [LogonSid, Everyone, wsSid, tempSid]
// - 完整性压低至 WinLowLabelSid (S-1-16-4096)
// - 增量合并 TokenDefaultDacl 保障孙进程匿名管道创建
Result<HANDLE> buildRestrictedSandboxToken(agent::SandboxMode mode,
                                           PSID world_sid,
                                           PSID low_label_sid,
                                           PSID workspace_sid,
                                           PSID temp_sid,
                                           const std::vector<PSID>& extra_write_sids) {
  HANDLE proc_token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY,
                        &proc_token)) {
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_TOKEN_OPEN_FAILED",
                       "OpenProcessToken failed (win32=" + std::to_string(GetLastError()) + ")");
  }

  DWORD needed = 0;
  GetTokenInformation(proc_token, TokenGroups, nullptr, 0, &needed);
  std::vector<uint8_t> groups_buf(needed);
  if (needed == 0 || !GetTokenInformation(proc_token, TokenGroups, groups_buf.data(), needed, &needed)) {
    CloseHandle(proc_token);
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_GROUPS_QUERY_FAILED",
                       "GetTokenInformation(TokenGroups) failed");
  }

  auto* groups = reinterpret_cast<TOKEN_GROUPS*>(groups_buf.data());
  PSID logon_sid = nullptr;
  for (DWORD i = 0; i < groups->GroupCount; ++i) {
    if ((groups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID &&
        groups->Groups[i].Sid != nullptr) {
      logon_sid = groups->Groups[i].Sid;
      break;
    }
  }
  if (logon_sid == nullptr) {
    CloseHandle(proc_token);
    return Error::make(ErrorDomain::Sandbox, "MISSING_LOGON_SID",
                       "No SE_GROUP_LOGON_ID found in current process token");
  }

  std::vector<SID_AND_ATTRIBUTES> restricting;
  restricting.push_back({logon_sid, 0});
  restricting.push_back({world_sid, 0});
  if (mode == agent::SandboxMode::WorkspaceWrite) {
    if (workspace_sid == nullptr) {
      CloseHandle(proc_token);
      return Error::make(ErrorDomain::Sandbox, "MISSING_WORKSPACE_SID",
                         "WorkspaceWrite requires workspace capability SID");
    }
    restricting.push_back({workspace_sid, 0});
    if (temp_sid != nullptr) {
      restricting.push_back({temp_sid, 0});
    }
    for (PSID esid : extra_write_sids) {
      if (esid != nullptr) restricting.push_back({esid, 0});
    }
  }

  HANDLE restricted = nullptr;
  const BOOL created = CreateRestrictedToken(
      proc_token,
      DISABLE_MAX_PRIVILEGE | WRITE_RESTRICTED,
      0, nullptr,
      0, nullptr,
      static_cast<DWORD>(restricting.size()),
      restricting.data(),
      &restricted);
  const DWORD create_err = GetLastError();
  CloseHandle(proc_token);
  if (!created || restricted == nullptr) {
    return Error::make(ErrorDomain::Sandbox, "RESTRICTED_TOKEN_FAILED",
                       "CreateRestrictedToken failed (win32=" + std::to_string(create_err) + ")");
  }

  // 压低令牌完整性级别至 Low (S-1-16-4096)（按完整 SID 长度分配缓冲区避免栈越界读）
  const DWORD low_sid_len = GetLengthSid(low_label_sid);
  std::vector<uint8_t> tml_buf(sizeof(TOKEN_MANDATORY_LABEL) + low_sid_len, 0);
  auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(tml_buf.data());
  tml->Label.Sid = low_label_sid;
  tml->Label.Attributes = SE_GROUP_INTEGRITY;
  if (!SetTokenInformation(restricted, TokenIntegrityLevel, tml_buf.data(), static_cast<DWORD>(tml_buf.size()))) {
    const DWORD err = GetLastError();
    CloseHandle(restricted);
    return Error::make(ErrorDomain::Sandbox, "TOKEN_INTEGRITY_FAILED",
                       "SetTokenInformation(TokenIntegrityLevel) failed (win32=" + std::to_string(err) + ")");
  }

  // 在现有 TokenDefaultDacl 基础上合入受限 SID 的 FILE_ALL_ACCESS，防止孙进程创建管道时报 EPERM
  DWORD dacl_needed = 0;
  GetTokenInformation(restricted, TokenDefaultDacl, nullptr, 0, &dacl_needed);
  std::vector<uint8_t> dacl_buf(dacl_needed);
  if (dacl_needed == 0 ||
      !GetTokenInformation(restricted, TokenDefaultDacl, dacl_buf.data(), dacl_needed, &dacl_needed)) {
    const DWORD err = GetLastError();
    CloseHandle(restricted);
    return Error::make(ErrorDomain::Sandbox, "DEFAULT_DACL_QUERY_FAILED",
                       "GetTokenInformation(TokenDefaultDacl) failed (win32=" + std::to_string(err) + ")");
  }
  auto* cur_default = reinterpret_cast<TOKEN_DEFAULT_DACL*>(dacl_buf.data());
  PSID default_grant_sid = (mode == agent::SandboxMode::WorkspaceWrite)
                               ? (temp_sid != nullptr ? temp_sid : workspace_sid)
                               : world_sid;
  EXPLICIT_ACCESS_W def_ea = makeExplicitSidAccess(default_grant_sid, GRANT_ACCESS, FILE_ALL_ACCESS, NO_INHERITANCE);
  PACL merged_default = nullptr;
  const DWORD merge_rc = SetEntriesInAclW(1, &def_ea, cur_default->DefaultDacl, &merged_default);
  if (merge_rc != ERROR_SUCCESS || merged_default == nullptr) {
    CloseHandle(restricted);
    return Error::make(ErrorDomain::Sandbox, "DEFAULT_DACL_MERGE_FAILED",
                       "SetEntriesInAclW(TokenDefaultDacl) failed (win32=" + std::to_string(merge_rc) + ")");
  }
  LocalFreeGuard merged_guard(merged_default);
  TOKEN_DEFAULT_DACL updated_dacl{merged_default};
  if (!SetTokenInformation(restricted, TokenDefaultDacl, &updated_dacl, sizeof(updated_dacl))) {
    const DWORD err = GetLastError();
    CloseHandle(restricted);
    return Error::make(ErrorDomain::Sandbox, "DEFAULT_DACL_SET_FAILED",
                       "SetTokenInformation(TokenDefaultDacl) failed (win32=" + std::to_string(err) + ")");
  }

  return restricted;
}

// 经统一 ChildEnvironment 净化宿主环境；workspace-write 再显式注入会话私有 TEMP/TMP。
std::vector<wchar_t> buildSandboxEnvironmentBlock(const std::wstring& private_temp_dir) {
  ChildEnvEntries explicit_env;
  if (!private_temp_dir.empty()) {
    const std::string temp_utf8 = utf::wideToUtf8(private_temp_dir);
    explicit_env.emplace_back("TEMP", temp_utf8);
    explicit_env.emplace_back("TMP", temp_utf8);
  }
  return buildChildEnvironmentBlock(explicit_env);
}

}  // namespace

WinSandboxGrantStats winSandboxGrantStats() noexcept {
  return WinSandboxGrantStats{
      g_grant_exact_skips.load(std::memory_order_relaxed),
      g_grant_acl_applies.load(std::memory_order_relaxed),
  };
}

// 为 ConPTY 等 CreateProcessAsUserW 入口准备受限令牌：复用普通沙箱的目录 ACL、限制 SID 与完整性设置。
Result<void*> prepareWinRestrictedProcessToken(agent::SandboxMode mode,
                                               const std::filesystem::path& workspace_root,
                                               const std::filesystem::path& private_temp_dir,
                                               const std::vector<std::string>& extra_writable_dirs,
                                               const std::vector<std::string>& extra_readonly_subpaths) {
  if (mode == agent::SandboxMode::DangerFullAccess) {
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_MODE_INVALID",
                       "danger-full-access does not use a restricted process token");
  }
  alignas(8) BYTE world_sid_buf[SECURITY_MAX_SID_SIZE]{};
  DWORD world_sz = sizeof(world_sid_buf);
  alignas(8) BYTE low_sid_buf[SECURITY_MAX_SID_SIZE]{};
  DWORD low_sz = sizeof(low_sid_buf);
  if (!CreateWellKnownSid(WinWorldSid, nullptr, world_sid_buf, &world_sz) ||
      !CreateWellKnownSid(WinLowLabelSid, nullptr, low_sid_buf, &low_sz)) {
    return Error::make(ErrorDomain::Sandbox, "WELL_KNOWN_SID_FAILED", "CreateWellKnownSid failed");
  }

  PSID ws_sid = nullptr;
  PSID temp_sid = nullptr;
  LocalFreeGuard ws_sid_guard;
  LocalFreeGuard temp_sid_guard;
  struct ExtraSidList {
    std::vector<PSID> owned;
    ~ExtraSidList() {
      for (PSID p : owned) {
        if (p != nullptr) LocalFree(p);
      }
    }
  } extra_sid_guard;
  std::vector<PSID> extra_write_sids;
  if (mode == agent::SandboxMode::WorkspaceWrite) {
    std::error_code ec;
    if (workspace_root.empty() || !std::filesystem::is_directory(workspace_root, ec)) {
      return Error::make(ErrorDomain::Sandbox, "WORKSPACE_DIR_MISSING",
                         "Workspace root directory does not exist: " + utf::wideToUtf8(workspace_root.wstring()));
    }
    const std::wstring ws_dir = canonicalizeDirWide(workspace_root);
    const std::wstring ws_sddl = deriveWorkspaceWriteSid(utf::wideToUtf8(ws_dir));
    if (!ConvertStringSidToSidW(ws_sddl.c_str(), &ws_sid) || ws_sid == nullptr) {
      return Error::make(ErrorDomain::Sandbox, "WS_SID_CONVERT_FAILED", "ConvertStringSidToSidW failed");
    }
    ws_sid_guard.ptr = ws_sid;
    if (auto gw = grantWriteDirectory(ws_dir, ws_sid, low_sid_buf, world_sid_buf); !gw) return gw.error();

    // 会话私有临时目录：与普通受限进程同语义（独立 temp capability SID，只允许该沙箱会话写入）。
    if (!private_temp_dir.empty()) {
      std::filesystem::create_directories(private_temp_dir, ec);
      if (ec || !std::filesystem::is_directory(private_temp_dir, ec)) {
        return Error::make(ErrorDomain::Sandbox, "SANDBOX_TEMP_CREATE_FAILED",
                           "Failed to create private sandbox temp directory");
      }
      const std::wstring temp_dir = canonicalizeDirWide(private_temp_dir);
      const std::wstring temp_sddl = deriveTempWriteSid(utf::wideToUtf8(temp_dir));
      if (!ConvertStringSidToSidW(temp_sddl.c_str(), &temp_sid) || temp_sid == nullptr) {
        return Error::make(ErrorDomain::Sandbox, "TEMP_SID_CONVERT_FAILED", "ConvertStringSidToSidW failed");
      }
      temp_sid_guard.ptr = temp_sid;
      if (auto gt = grantWriteDirectory(temp_dir, temp_sid, low_sid_buf, world_sid_buf); !gt) return gt.error();
    }

    // 与一次性受限进程一致的 linked worktree 额外可写目录：独立 capability SID 授权并加入限制 SID 列表。
    // 只读子路径（common/.git/hooks 等）与可写候选重叠时一律跳过授权，确保 hooks 永远不可被持久 PTY 篡改。
    std::vector<std::wstring> readonly_canon;
    for (const auto& ro_u8 : extra_readonly_subpaths) {
      if (ro_u8.empty()) continue;
      const std::filesystem::path rp(utf::utf8ToWide(ro_u8));
      std::error_code rec;
      if (std::filesystem::is_directory(rp, rec)) readonly_canon.push_back(canonicalizeDirWide(rp));
    }
    for (const auto& extra_u8 : extra_writable_dirs) {
      if (extra_u8.empty()) continue;
      const std::filesystem::path ep(utf::utf8ToWide(extra_u8));
      std::error_code eec;
      if (!std::filesystem::is_directory(ep, eec)) continue;
      const std::wstring canon_ep = canonicalizeDirWide(ep);
      bool overlaps_readonly = false;
      for (const auto& ro : readonly_canon) {
        if (isSameOrNestedDir(ro, canon_ep) || isSameOrNestedDir(canon_ep, ro)) {
          overlaps_readonly = true;
          break;
        }
      }
      if (overlaps_readonly) continue;
      const std::wstring ep_sddl = deriveWorkspaceWriteSid(utf::wideToUtf8(canon_ep));
      PSID ep_sid = nullptr;
      if (ConvertStringSidToSidW(ep_sddl.c_str(), &ep_sid) && ep_sid != nullptr) {
        extra_sid_guard.owned.push_back(ep_sid);
        if (auto ge = grantWriteDirectory(canon_ep, ep_sid, low_sid_buf, world_sid_buf); ge) {
          extra_write_sids.push_back(ep_sid);
        }
      }
    }
  }

  auto tok = buildRestrictedSandboxToken(mode, world_sid_buf, low_sid_buf, ws_sid, temp_sid, extra_write_sids);
  if (!tok) return tok.error();
  return static_cast<void*>(tok.value());
}

bool isCurrentProcessWriteRestricted() noexcept {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &tok)) return false;
  if (IsTokenRestricted(tok)) {
    CloseHandle(tok);
    return true;
  }
  alignas(8) BYTE world_sid[SECURITY_MAX_SID_SIZE]{};
  DWORD sz = sizeof(world_sid);
  bool write_restricted = false;
  if (CreateWellKnownSid(WinWorldSid, nullptr, world_sid, &sz)) {
    SID_AND_ATTRIBUTES saa{world_sid, 0};
    HANDLE probe = nullptr;
    if (CreateRestrictedToken(tok, WRITE_RESTRICTED, 0, nullptr, 0, nullptr, 1, &saa, &probe)) {
      CloseHandle(probe);
    } else if (GetLastError() == ERROR_INVALID_PARAMETER) {
      write_restricted = true;
    }
  }
  CloseHandle(tok);
  return write_restricted;
}

Result<void> provisionWinSandboxDirectory(const std::filesystem::path& dir, bool is_temp_dir) {
  std::error_code ec;
  if (dir.empty() || !std::filesystem::is_directory(dir, ec)) {
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_DIR_MISSING", "Directory does not exist");
  }
  alignas(8) BYTE world_sid_buf[SECURITY_MAX_SID_SIZE]{};
  DWORD world_sz = sizeof(world_sid_buf);
  alignas(8) BYTE low_sid_buf[SECURITY_MAX_SID_SIZE]{};
  DWORD low_sz = sizeof(low_sid_buf);
  if (!CreateWellKnownSid(WinWorldSid, nullptr, world_sid_buf, &world_sz) ||
      !CreateWellKnownSid(WinLowLabelSid, nullptr, low_sid_buf, &low_sz)) {
    return Error::make(ErrorDomain::Sandbox, "WELL_KNOWN_SID_FAILED", "CreateWellKnownSid failed");
  }
  const std::wstring canon_w = canonicalizeDirWide(dir);
  const std::string canon_u8 = utf::wideToUtf8(canon_w);
  const std::wstring sddl = is_temp_dir ? deriveTempWriteSid(canon_u8) : deriveWorkspaceWriteSid(canon_u8);
  PSID cap_sid = nullptr;
  if (!ConvertStringSidToSidW(sddl.c_str(), &cap_sid) || cap_sid == nullptr) {
    return Error::make(ErrorDomain::Sandbox, "SID_CONVERT_FAILED", "ConvertStringSidToSidW failed");
  }
  LocalFreeGuard sid_guard(cap_sid);
  return grantWriteDirectory(canon_w, cap_sid, low_sid_buf, world_sid_buf);
}

void revokeWinSandboxDirectory(const std::filesystem::path& dir, bool is_temp_dir) noexcept {
  std::error_code ec;
  if (dir.empty() || !std::filesystem::exists(dir, ec)) return;
  const std::wstring canon_w = canonicalizeDirWide(dir);
  const std::wstring sddl = is_temp_dir ? deriveTempWriteSid(utf::wideToUtf8(canon_w))
                                        : deriveWorkspaceWriteSid(utf::wideToUtf8(canon_w));
  PSID cap_sid = nullptr;
  if (ConvertStringSidToSidW(sddl.c_str(), &cap_sid) && cap_sid != nullptr) {
    revokeWriteDirectoryBestEffort(canon_w, cap_sid);
    LocalFree(cap_sid);
  }
}

void acquireWinSandboxSharedDir(const std::filesystem::path& dir) noexcept {
  if (dir.empty()) return;
  try {
    const std::wstring key = normalizeSharedDirKey(canonicalizeDirWide(dir));
    std::scoped_lock lk(sharedDirLeaseMutex());
    ++sharedDirLeaseCounts()[key];
  } catch (...) {
  }
}

void releaseWinSandboxSharedDir(const std::filesystem::path& dir) noexcept {
  if (dir.empty()) return;
  bool should_revoke = false;
  try {
    const std::wstring key = normalizeSharedDirKey(canonicalizeDirWide(dir));
    std::scoped_lock lk(sharedDirLeaseMutex());
    auto& counts = sharedDirLeaseCounts();
    if (auto it = counts.find(key); it != counts.end()) {
      if (it->second <= 1) {
        counts.erase(it);
        should_revoke = true;
      } else {
        --it->second;
      }
    }
  } catch (...) {
  }
  if (should_revoke) {
    revokeWinSandboxDirectory(dir, false);
  }
}

void cleanupWinSandboxTempDir(const std::filesystem::path& temp_dir) noexcept {
  std::error_code ec;
  if (temp_dir.empty() || !std::filesystem::exists(temp_dir, ec)) return;
  const std::wstring canon_w = canonicalizeDirWide(temp_dir);
  const std::wstring sddl = deriveTempWriteSid(utf::wideToUtf8(canon_w));
  PSID temp_sid = nullptr;
  if (ConvertStringSidToSidW(sddl.c_str(), &temp_sid) && temp_sid != nullptr) {
    revokeWriteDirectoryBestEffort(canon_w, temp_sid);
    LocalFree(temp_sid);
  }
  std::filesystem::remove_all(temp_dir, ec);
}

Result<std::shared_ptr<ManagedProcess>> spawnSandboxedManagedProcess(
    const agent::ProcessRequest& req,
    std::string_view workspace_root,
    agent::SandboxMode mode,
    std::stop_token stop) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "Command cancelled before launch");
  }
  const std::wstring w_ws = canonicalizeDirWide(std::filesystem::path(utf::utf8ToWide(workspace_root)));
  const std::wstring w_cwd = req.cwd.empty()
                                 ? w_ws
                                 : canonicalizeDirWide(std::filesystem::path(utf::utf8ToWide(req.cwd)));

  // 完全访问模式下优先领取一次性预热待命 pwsh 槽，免除每条命令的 .NET/pwsh 冷启动开销
  if (mode == agent::SandboxMode::DangerFullAccess) {
    if (auto warm = tryAcquireWarmWinPwsh(std::filesystem::path(w_cwd), req.command, req.max_output_bytes)) {
      return warm;
    }
  }

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (!job) {
    return Error::make(ErrorDomain::Sandbox, "JOB_CREATE_FAILED", "CreateJobObjectW failed");
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
  jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE in_rd = nullptr, in_wr = nullptr;
  HANDLE out_rd = nullptr, out_wr = nullptr;
  HANDLE err_rd = nullptr, err_wr = nullptr;
  if (!CreatePipe(&in_rd, &in_wr, &sa, 0) ||
      !createWinOverlappedPipe(out_rd, out_wr) ||
      !createWinOverlappedPipe(err_rd, err_wr)) {
    if (in_rd) CloseHandle(in_rd);
    if (in_wr) CloseHandle(in_wr);
    if (out_rd) CloseHandle(out_rd);
    if (out_wr) CloseHandle(out_wr);
    if (err_rd) CloseHandle(err_rd);
    if (err_wr) CloseHandle(err_wr);
    CloseHandle(job);
    return Error::make(ErrorDomain::Io, "PIPE_CREATE_FAILED", "Failed to create process stdio pipes");
  }
  // stdin 写端不继承并在子进程拉起后立即关闭，提供干净的立即 EOF
  SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOEXW siex{};
  siex.StartupInfo.cb = sizeof(siex);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  siex.StartupInfo.wShowWindow = SW_HIDE;
  siex.StartupInfo.hStdInput = in_rd;
  siex.StartupInfo.hStdOutput = out_wr;
  siex.StartupInfo.hStdError = err_wr;

  // 显式白名单继承子进程三路管道句柄（排序去重，杜绝泄漏宿主 JSON-RPC / 文件锁句柄）
  std::vector<HANDLE> inherit_handles;
  for (HANDLE h : {in_rd, out_wr, err_wr}) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) inherit_handles.push_back(h);
  }
  std::sort(inherit_handles.begin(), inherit_handles.end());
  inherit_handles.erase(std::unique(inherit_handles.begin(), inherit_handles.end()), inherit_handles.end());

  SIZE_T attr_list_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_list_size);
  std::vector<unsigned char> attr_buf(attr_list_size);
  bool attr_initialized = false;
  DWORD ext_flag = 0;
  if (!attr_buf.empty() && !inherit_handles.empty()) {
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_list_size)) {
      attr_initialized = true;
      if (UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                    inherit_handles.data(), inherit_handles.size() * sizeof(HANDLE),
                                    nullptr, nullptr)) {
        ext_flag = EXTENDED_STARTUPINFO_PRESENT;
      }
    }
  }
  if (ext_flag == 0) {
    siex.StartupInfo.cb = sizeof(STARTUPINFOW);
  }

  std::optional<std::filesystem::path> temp_script;
  std::wstring cmdline = buildWindowsShellCommandLine(detectHostShellRuntime(), req.command, temp_script);

  auto cleanupEarlyHandles = [&]() {
    if (attr_initialized) {
      DeleteProcThreadAttributeList(siex.lpAttributeList);
      attr_initialized = false;
    }
    CloseHandle(in_rd);
    CloseHandle(in_wr);
    CloseHandle(out_rd);
    CloseHandle(out_wr);
    CloseHandle(err_rd);
    CloseHandle(err_wr);
    CloseHandle(job);
    if (temp_script.has_value()) {
      std::error_code ec;
      std::filesystem::remove(*temp_script, ec);
    }
  };

  PROCESS_INFORMATION pi{};
  BOOL launched = FALSE;
  DWORD launch_err = 0;
  std::optional<std::filesystem::path> owned_sandbox_temp;

  if (mode == agent::SandboxMode::DangerFullAccess) {
    // 完全访问模式同样使用净化后的环境块：只保留非敏感宿主变量，绝不让密钥因继承进入子进程。
    std::vector<wchar_t> full_env = buildSandboxEnvironmentBlock({});
    launched = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                              CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | ext_flag,
                              full_env.data(), w_cwd.c_str(), &siex.StartupInfo, &pi);
    launch_err = GetLastError();
  } else {
    alignas(8) BYTE world_sid_buf[SECURITY_MAX_SID_SIZE]{};
    DWORD world_sz = sizeof(world_sid_buf);
    alignas(8) BYTE low_sid_buf[SECURITY_MAX_SID_SIZE]{};
    DWORD low_sz = sizeof(low_sid_buf);
    if (!CreateWellKnownSid(WinWorldSid, nullptr, world_sid_buf, &world_sz) ||
        !CreateWellKnownSid(WinLowLabelSid, nullptr, low_sid_buf, &low_sz)) {
      cleanupEarlyHandles();
      return Error::make(ErrorDomain::Sandbox, "WELL_KNOWN_SID_FAILED", "CreateWellKnownSid failed");
    }

    PSID ws_sid = nullptr;
    PSID temp_sid = nullptr;
    LocalFreeGuard ws_sid_guard;
    LocalFreeGuard temp_sid_guard;
    struct ExtraSidsGuard {
      std::vector<PSID> owned;
      ~ExtraSidsGuard() {
        for (PSID p : owned) {
          if (p != nullptr) LocalFree(p);
        }
      }
    } extra_sid_guard;
    std::vector<PSID> extra_write_sids;
    std::wstring canon_temp_w;

    if (mode == agent::SandboxMode::WorkspaceWrite) {
      std::error_code ec;
      if (!std::filesystem::is_directory(w_ws, ec)) {
        cleanupEarlyHandles();
        return Error::make(ErrorDomain::Sandbox, "WORKSPACE_DIR_MISSING",
                           "Workspace root directory does not exist: " + std::string(workspace_root));
      }

      const std::wstring ws_sddl = deriveWorkspaceWriteSid(utf::wideToUtf8(w_ws));
      if (!ConvertStringSidToSidW(ws_sddl.c_str(), &ws_sid) || ws_sid == nullptr) {
        cleanupEarlyHandles();
        return Error::make(ErrorDomain::Sandbox, "WS_SID_CONVERT_FAILED", "ConvertStringSidToSidW failed");
      }
      ws_sid_guard.ptr = ws_sid;

      auto gw = grantWriteDirectory(w_ws, ws_sid, low_sid_buf, world_sid_buf, stop);
      if (!gw) {
        cleanupEarlyHandles();
        return gw.error();
      }

      std::filesystem::path temp_path;
      if (!req.sandbox_temp_dir.empty()) {
        temp_path = std::filesystem::path(utf::utf8ToWide(req.sandbox_temp_dir));
        std::filesystem::create_directories(temp_path, ec);
      } else {
        wchar_t sys_tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, sys_tmp);
        temp_path = std::filesystem::path(sys_tmp) / L"dsh-sandbox-temp" /
                    utf::utf8ToWide("cmd-" + crypto::randomUuidV4());
        std::filesystem::create_directories(temp_path, ec);
        owned_sandbox_temp = temp_path;
      }

      if (std::filesystem::is_directory(temp_path, ec)) {
        canon_temp_w = canonicalizeDirWide(temp_path);
        const std::wstring temp_sddl = deriveTempWriteSid(utf::wideToUtf8(canon_temp_w));
        if (ConvertStringSidToSidW(temp_sddl.c_str(), &temp_sid) && temp_sid != nullptr) {
          temp_sid_guard.ptr = temp_sid;
          auto gt = grantWriteDirectory(canon_temp_w, temp_sid, low_sid_buf, world_sid_buf);
          if (!gt) {
            if (owned_sandbox_temp.has_value()) cleanupWinSandboxTempDir(*owned_sandbox_temp);
            cleanupEarlyHandles();
            return gt.error();
          }
        }
      }
      // 授权额外可写目录（如 linked git worktree 共享目录，复用 exact_skips 避免重复刷 ACL）
      for (const auto& extra_u8 : req.extra_writable_dirs) {
        if (extra_u8.empty()) continue;
        const std::filesystem::path ep(utf::utf8ToWide(extra_u8));
        if (!std::filesystem::is_directory(ep, ec)) continue;
        const std::wstring canon_ep = canonicalizeDirWide(ep);
        const std::wstring ep_sddl = deriveWorkspaceWriteSid(utf::wideToUtf8(canon_ep));
        PSID ep_sid = nullptr;
        if (ConvertStringSidToSidW(ep_sddl.c_str(), &ep_sid) && ep_sid != nullptr) {
          extra_sid_guard.owned.push_back(ep_sid);
          if (auto ge = grantWriteDirectory(canon_ep, ep_sid, low_sid_buf, world_sid_buf); ge) {
            extra_write_sids.push_back(ep_sid);
          }
        }
      }
    }

    auto tok = buildRestrictedSandboxToken(mode, world_sid_buf, low_sid_buf, ws_sid, temp_sid, extra_write_sids);
    if (!tok) {
      if (owned_sandbox_temp.has_value()) cleanupWinSandboxTempDir(*owned_sandbox_temp);
      cleanupEarlyHandles();
      return tok.error();
    }

    // 受限 Low Integrity 令牌无法自建 conhost.exe（CREATE_NO_WINDOW 或无控制台宿主都会触发 0xC0000142）；
    // 当宿主为 GUI 进程或无头环境（无控制台）时，由中完整性宿主通过 std::call_once 仅初始化一次隐藏共享控制台
    static std::once_flag host_console_once;
    std::call_once(host_console_once, []() {
      if (GetConsoleWindow() == nullptr && AllocConsole()) {
        if (HWND cw = GetConsoleWindow(); cw != nullptr) {
          ShowWindow(cw, SW_HIDE);
        }
      }
    });

    // 在 WinSta0 窗口站下统一显式绑定到 "WinSta0\Default" 桌面：
    // 防止在自定义受限桌面（如隔离沙箱/无窗口桌面）或 lpDesktop=nullptr 时，低完整性受限令牌因缺少桌面对象访问权限而在 user32 初始化阶段触发 0xC0000142
    std::wstring desktop_name = L"WinSta0\\Default";
    {
      wchar_t winsta[128]{};
      wchar_t desk[128]{};
      DWORD needed_bytes = 0;
      const bool has_ws = GetProcessWindowStation() != nullptr &&
                          GetUserObjectInformationW(GetProcessWindowStation(), UOI_NAME, winsta, sizeof(winsta), &needed_bytes);
      const bool has_dk = GetThreadDesktop(GetCurrentThreadId()) != nullptr &&
                          GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desk, sizeof(desk), &needed_bytes);
      if (has_ws && winsta[0] != L'\0' && std::wstring_view(winsta) != L"WinSta0" && has_dk && desk[0] != L'\0') {
        desktop_name = std::wstring(winsta) + L"\\" + desk;
      }
    }

    // 传 STARTUPINFOW（不带 PROC_THREAD_ATTRIBUTE_HANDLE_LIST 与 CREATE_NO_WINDOW），
    // 与原版 DSH windows-acl 沙箱保持一致；环境块始终显式提供，避免绕过净化继承宿主敏感变量。
    std::vector<wchar_t> restricted_env = buildSandboxEnvironmentBlock(canon_temp_w);
    const DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;

    STARTUPINFOW si_restricted = siex.StartupInfo;
    si_restricted.cb = sizeof(STARTUPINFOW);
    si_restricted.lpDesktop = desktop_name.data();
    launched = CreateProcessAsUserW(tok.value(), nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                    flags, restricted_env.data(), w_cwd.c_str(), &si_restricted, &pi);
    launch_err = GetLastError();
    CloseHandle(tok.value());
  }

  if (attr_initialized) {
    DeleteProcThreadAttributeList(siex.lpAttributeList);
    attr_initialized = false;
  }

  CloseHandle(in_rd);
  CloseHandle(in_wr);
  CloseHandle(out_wr);
  CloseHandle(err_wr);

  if (!launched) {
    CloseHandle(out_rd);
    CloseHandle(err_rd);
    CloseHandle(job);
    if (temp_script.has_value()) {
      std::error_code ec;
      std::filesystem::remove(*temp_script, ec);
    }
    if (owned_sandbox_temp.has_value()) {
      cleanupWinSandboxTempDir(*owned_sandbox_temp);
    }
    DSH_LOG_ERROR("sandbox", "Failed to spawn command under mode=" + std::string(agent::sandboxModeName(mode)) +
                                 " win32=" + std::to_string(launch_err));
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_SPAWN_FAILED",
                       "Failed to spawn command (win32=" + std::to_string(launch_err) + ")");
  }

  if (!AssignProcessToJobObject(job, pi.hProcess)) {
    const DWORD assign_err = GetLastError();
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(out_rd);
    CloseHandle(err_rd);
    CloseHandle(job);
    if (temp_script.has_value()) {
      std::error_code ec;
      std::filesystem::remove(*temp_script, ec);
    }
    if (owned_sandbox_temp.has_value()) cleanupWinSandboxTempDir(*owned_sandbox_temp);
    return Error::make(ErrorDomain::Sandbox, "JOB_ASSIGN_FAILED",
                       "AssignProcessToJobObject failed (win32=" + std::to_string(assign_err) + ")");
  }
  const uint64_t root_creation_time = queryWinProcessCreationTime(pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  std::function<void()> on_destroy;
  if (owned_sandbox_temp.has_value()) {
    on_destroy = [dir = std::move(*owned_sandbox_temp)]() { cleanupWinSandboxTempDir(dir); };
  }
  return createWinManagedProcess(
      job, pi.hProcess, pi.dwProcessId, root_creation_time, out_rd, err_rd,
      std::move(temp_script), std::move(on_destroy), req.max_output_bytes);
}

Result<agent::ProcessResult> runSandboxedCommand(const agent::ProcessRequest& req,
                                          std::string_view workspace_root,
                                          agent::SandboxMode mode,
                                          std::stop_token stop) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "ABORTED", "Command cancelled before launch");
  }

  auto spawned = spawnSandboxedManagedProcess(req, workspace_root, mode, stop);
  if (!spawned) return spawned.error();

  auto proc = spawned.value();
  const bool exited = proc->waitForExit(std::max<int64_t>(req.timeout_ms, 100), stop);

  agent::ProcessResult res;
  if (!exited) {
    if (stop.stop_requested()) {
      res.cancelled = true;
    } else {
      res.timed_out = true;
    }
    proc->terminateTree();
    (void)proc->waitForExit(2000, {});
  }

  res.exit_code = proc->exitCode();
  res.stdout_text = proc->stdoutBuffer().readAll();
  res.stderr_text = proc->stderrBuffer().readAll();
  if (res.stdout_text.size() > req.max_output_bytes) {
    res.stdout_text = utf::capUtf8Prefix(res.stdout_text, req.max_output_bytes);
  }
  if (res.stderr_text.size() > req.max_output_bytes) {
    res.stderr_text = utf::capUtf8Prefix(res.stderr_text, req.max_output_bytes);
  }
  return res;
}

}  // namespace dsh::exec
