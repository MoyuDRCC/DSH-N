#include "plugin/desktop/cua/cua_types.h"

#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <appmodel.h>
#  include <dwmapi.h>
#  include <objbase.h>
#  include <propkey.h>
#  include <propsys.h>
#  include <roapi.h>
#  include <shellapi.h>
#  include <shlobj.h>
#  include <shobjidl.h>
#  include <winstring.h>
#  include <windows.graphics.capture.h>
#endif

namespace dsh::plugin::cua {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return out;
}

std::string trimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return std::string(s);
}

std::string formatHwndId(uintptr_t hwnd_val) {
  std::ostringstream ss;
  ss << "0x" << std::hex << std::uppercase << hwnd_val;
  return ss.str();
}

std::optional<uintptr_t> parseHwndId(std::string_view raw) {
  const std::string t = trimAscii(raw);
  if (t.empty()) return std::nullopt;
  try {
    size_t idx = 0;
    const unsigned long long v = std::stoull(t, &idx, 0);
    if (idx != t.size() || v == 0) return std::nullopt;
    return static_cast<uintptr_t>(v);
  } catch (...) {
    return std::nullopt;
  }
}

bool matchesBlockedKeywords(std::string_view hay, const std::vector<std::string>& blocked) {
  if (blocked.empty()) return false;
  const std::string low = toLowerAscii(hay);
  for (const auto& kw : blocked) {
    const std::string lkw = toLowerAscii(trimAscii(kw));
    if (!lkw.empty() && low.find(lkw) != std::string::npos) return true;
  }
  return false;
}

#ifdef _WIN32

namespace {

struct ScopedComSta {
  bool owned = false;
  ScopedComSta() {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    owned = (hr == S_OK || hr == S_FALSE);
  }
  ~ScopedComSta() {
    if (owned) CoUninitialize();
  }
};

std::string canonicalizePathKey(std::string_view p) {
  std::string out = toLowerAscii(trimAscii(p));
  std::replace(out.begin(), out.end(), '/', '\\');
  return out;
}

// 追踪经 launchDesktopApp 启动且仍在运行的进程句柄（防止启动器外壳拉起异名 exe 窗口时漏判归属，同时避免 PID 复用串号）
class LaunchedProcessTracker {
public:
  struct Entry {
    DWORD pid = 0;
    HANDLE handle = nullptr;
  };

  ~LaunchedProcessTracker() {
    std::scoped_lock lk(mu_);
    for (auto& [_, vec] : by_app_) {
      for (auto& e : vec) {
        if (e.handle) CloseHandle(e.handle);
      }
    }
    by_app_.clear();
  }

  void recordHandle(const std::string& app_id, HANDLE hproc) {
    if (app_id.empty() || !hproc) return;
    const DWORD pid = GetProcessId(hproc);
    if (pid == 0) {
      CloseHandle(hproc);
      return;
    }
    std::scoped_lock lk(mu_);
    auto& vec = by_app_[app_id];
    pruneLocked(vec);
    for (const auto& e : vec) {
      if (e.pid == pid) {
        CloseHandle(hproc);
        return;
      }
    }
    vec.push_back(Entry{pid, hproc});
  }

  bool ownsPid(std::string_view app_id, uint32_t pid) {
    if (app_id.empty() || pid == 0) return false;
    std::scoped_lock lk(mu_);
    auto it = by_app_.find(std::string(app_id));
    if (it == by_app_.end()) return false;
    pruneLocked(it->second);
    if (it->second.empty()) {
      by_app_.erase(it);
      return false;
    }
    for (const auto& e : it->second) {
      if (e.pid == static_cast<DWORD>(pid)) return true;
    }
    return false;
  }

private:
  static void pruneLocked(std::vector<Entry>& vec) {
    for (size_t i = vec.size(); i-- > 0;) {
      DWORD code = 0;
      const bool alive = vec[i].handle && GetExitCodeProcess(vec[i].handle, &code) && code == STILL_ACTIVE;
      if (!alive) {
        if (vec[i].handle) CloseHandle(vec[i].handle);
        vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
      }
    }
  }

  std::mutex mu_;
  std::unordered_map<std::string, std::vector<Entry>> by_app_;
};

LaunchedProcessTracker& launchedProcessTracker() {
  static LaunchedProcessTracker tracker;
  return tracker;
}

struct ProcessIntegrityInfo {
  uint32_t integrity_rid = 0;
  bool ui_access = false;
  bool elevated = false;
  bool query_ok = false;
};

std::string pathFilenameUtf8Lower(std::string_view u8_path) {
  if (u8_path.empty()) return {};
  return toLowerAscii(utf::wideToUtf8(std::filesystem::path(utf::utf8ToWide(u8_path)).filename().wstring()));
}

std::string pathExtUtf8Lower(const std::filesystem::path& p) {
  return toLowerAscii(utf::wideToUtf8(p.extension().wstring()));
}

ProcessIntegrityInfo queryProcessIntegrity(HANDLE proc_handle) {
  ProcessIntegrityInfo out;
  HANDLE tok = nullptr;
  if (!OpenProcessToken(proc_handle, TOKEN_QUERY, &tok) || !tok) {
    // Medium 权限进程可按 PROCESS_QUERY_LIMITED_INFORMATION 打开同用户提权进程，但 OpenProcessToken 会返回 ACCESS_DENIED
    out.elevated = (GetLastError() == ERROR_ACCESS_DENIED);
    return out;
  }

  // 读取真实 TokenIntegrityLevel RID（如 Medium 0x2000 / High 0x3000 / System 0x4000）
  DWORD needed = 0;
  GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &needed);
  if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed >= sizeof(TOKEN_MANDATORY_LABEL)) {
    std::vector<uint8_t> buf(needed);
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), needed, &needed)) {
      const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
      if (label->Label.Sid) {
        const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
        if (count > 0) {
          out.integrity_rid = *GetSidSubAuthority(label->Label.Sid, static_cast<DWORD>(count - 1));
          out.query_ok = true;
        }
      }
    }
  }

  DWORD ui_acc = 0;
  DWORD sz = 0;
  if (GetTokenInformation(tok, TokenUIAccess, &ui_acc, sizeof(ui_acc), &sz)) {
    out.ui_access = (ui_acc != 0);
  }
  TOKEN_ELEVATION elev{};
  if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz)) {
    out.elevated = (elev.TokenIsElevated != 0);
  }
  if (out.query_ok && out.integrity_rid >= SECURITY_MANDATORY_HIGH_RID) {
    out.elevated = true;
  }
  CloseHandle(tok);
  return out;
}

const ProcessIntegrityInfo& selfProcessIntegrity() {
  static const ProcessIntegrityInfo s_self = queryProcessIntegrity(GetCurrentProcess());
  return s_self;
}

bool isProcessElevated(HANDLE proc_handle) {
  return queryProcessIntegrity(proc_handle).elevated;
}

bool queryWindowAumid(HWND hwnd, std::string& out_aumid) {
  IPropertyStore* store = nullptr;
  if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) || !store) return false;
  PROPVARIANT pv;
  PropVariantInit(&pv);
  bool found = false;
  if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal && *pv.pwszVal) {
    out_aumid = utf::wideToUtf8(pv.pwszVal);
    found = !out_aumid.empty();
  }
  PropVariantClear(&pv);
  store->Release();
  return found;
}

bool queryProcessInfo(DWORD pid, std::string& exe_path, std::string& exe_name, std::string& aumid, bool& elevated) {
  exe_path.clear();
  exe_name.clear();
  elevated = false;
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) {
    // 标准权限进程无法打开管理员提权进程句柄：标记为提权目标，防止误判为普通进程绕过策略
    elevated = (GetLastError() == ERROR_ACCESS_DENIED);
    return false;
  }
  wchar_t buf[MAX_PATH * 2]{};
  DWORD sz = static_cast<DWORD>(std::size(buf));
  if (QueryFullProcessImageNameW(proc, 0, buf, &sz) && sz > 0) {
    std::filesystem::path fp(buf);
    exe_path = utf::wideToUtf8(fp.wstring());
    exe_name = utf::wideToUtf8(fp.filename().wstring());
  }
  if (aumid.empty()) {
    UINT32 len = 0;
    if (GetApplicationUserModelId(proc, &len, nullptr) == ERROR_INSUFFICIENT_BUFFER && len > 1 && len < 512) {
      std::wstring abuf(len, L'\0');
      if (GetApplicationUserModelId(proc, &len, abuf.data()) == ERROR_SUCCESS) {
        if (!abuf.empty() && abuf.back() == L'\0') abuf.pop_back();
        aumid = utf::wideToUtf8(abuf);
      }
    }
  }
  elevated = isProcessElevated(proc);
  CloseHandle(proc);
  return !exe_path.empty();
}

std::string makeAppId(std::string_view aumid, std::string_view exe_path, DWORD pid) {
  if (!aumid.empty()) return "aumid:" + toLowerAscii(trimAscii(aumid));
  if (!exe_path.empty()) return "exe:" + canonicalizePathKey(exe_path);
  return "pid:" + std::to_string(pid);
}

// 将 shell:AppsFolder 中带 KnownFolder GUID 前缀的 Win32 AUMID（如 {1AC14E77-...}\charmap.exe）展开为真实 .exe 路径
std::string resolveKnownFolderAumidExe(std::string_view aumid,
                                       std::unordered_map<std::string, std::filesystem::path>* folder_cache = nullptr) {
  if (aumid.size() < 40 || aumid[0] != '{') return {};
  const size_t close = aumid.find('}');
  if (close != 37 || close + 2 >= aumid.size() || (aumid[close + 1] != '\\' && aumid[close + 1] != '/')) return {};
  const std::string guid_key = toLowerAscii(aumid.substr(0, close + 1));

  std::filesystem::path base_path;
  if (folder_cache) {
    if (auto it = folder_cache->find(guid_key); it != folder_cache->end()) {
      base_path = it->second;
    }
  }
  if (base_path.empty()) {
    const std::wstring guid_w = utf::utf8ToWide(aumid.substr(0, close + 1));
    GUID folder_id{};
    if (FAILED(CLSIDFromString(guid_w.c_str(), &folder_id))) return {};
    PWSTR base_dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(folder_id, 0, nullptr, &base_dir)) || !base_dir) return {};
    base_path = std::filesystem::path(base_dir);
    CoTaskMemFree(base_dir);
    if (folder_cache) (*folder_cache)[guid_key] = base_path;
  }

  std::filesystem::path full = (base_path / utf::utf8ToWide(aumid.substr(close + 2))).lexically_normal();
  std::error_code ec;
  if (std::filesystem::is_regular_file(full, ec) && pathExtUtf8Lower(full) == ".exe") {
    return utf::wideToUtf8(full.wstring());
  }
  return {};
}

bool isTopLevelCandidateWindow(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
  if (GetWindow(hwnd, GW_OWNER) != nullptr) return false;
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if ((ex & WS_EX_TOOLWINDOW) != 0) return false;
  // 排除无标题的 WS_EX_NOACTIVATE 系统叠层（如 IME Input Indicator overlay window）
  if ((ex & WS_EX_NOACTIVATE) != 0 && GetWindowTextLengthW(hwnd) == 0) return false;
  BOOL cloaked = FALSE;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
    return false;
  }
  // 无条件排除顶层 Windows.UI.Core.CoreWindow，过滤 UWP 瞬态内容窗及无宿主系统壳窗（不影响 ApplicationFrameHost 子窗穿透）
  wchar_t cls[257]{};
  const int cls_len = GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
  if (cls_len <= 0 || _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
    return false;
  }
  return true;
}

CuaWindowInfo inspectWindow(HWND hwnd) {
  CuaWindowInfo info;
  info.hwnd_val = reinterpret_cast<uintptr_t>(hwnd);
  info.window_id = formatHwndId(info.hwnd_val);
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  info.pid = static_cast<uint32_t>(pid);

  wchar_t tbuf[512]{};
  const int tlen = GetWindowTextW(hwnd, tbuf, static_cast<int>(std::size(tbuf)));
  if (tlen > 0) info.title = utf::wideToUtf8(std::wstring_view(tbuf, static_cast<size_t>(tlen)));

  std::string aumid;
  (void)queryWindowAumid(hwnd, aumid);
  (void)queryProcessInfo(pid, info.exe_path, info.exe_name, aumid, info.elevated);

  // Windows 10/11 UWP 应用顶层窗口由 ApplicationFrameHost.exe 托管，需穿透子窗口读取真实 CoreWindow 进程与 AUMID
  if (toLowerAscii(info.exe_name) == "applicationframehost.exe") {
    struct ChildUwpCtx {
      DWORD host_pid = 0;
      DWORD real_pid = 0;
    } cctx{pid, 0};
    EnumChildWindows(
        hwnd,
        [](HWND child, LPARAM lp) -> BOOL {
          auto* c = reinterpret_cast<ChildUwpCtx*>(lp);
          DWORD cpid = 0;
          GetWindowThreadProcessId(child, &cpid);
          if (cpid != 0 && cpid != c->host_pid) {
            c->real_pid = cpid;
            return FALSE;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&cctx));
    if (cctx.real_pid != 0) {
      std::string uwp_exe, uwp_name, uwp_aumid;
      bool uwp_elev = false;
      if (queryProcessInfo(cctx.real_pid, uwp_exe, uwp_name, uwp_aumid, uwp_elev) || !uwp_aumid.empty()) {
        info.pid = static_cast<uint32_t>(cctx.real_pid);
        if (!uwp_exe.empty()) info.exe_path = std::move(uwp_exe);
        if (!uwp_name.empty()) info.exe_name = std::move(uwp_name);
        if (!uwp_aumid.empty()) aumid = std::move(uwp_aumid);
        info.elevated = info.elevated || uwp_elev;
      }
    }
  }
  info.app_id = makeAppId(aumid, info.exe_path, static_cast<DWORD>(info.pid));

  RECT rc{};
  if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
    GetWindowRect(hwnd, &rc);
  }
  info.left = rc.left;
  info.top = rc.top;
  info.width = std::max<int>(0, rc.right - rc.left);
  info.height = std::max<int>(0, rc.bottom - rc.top);
  info.dpi = GetDpiForWindow(hwnd);
  if (info.dpi == 0) info.dpi = 96;
  info.minimized = (IsIconic(hwnd) != FALSE);
  info.foreground = (GetForegroundWindow() == hwnd);
  return info;
}

bool checkWgcSupported() {
  using namespace ABI::Windows::Graphics::Capture;
  const HRESULT init_hr = RoInitialize(RO_INIT_MULTITHREADED);
  const bool ro_owned = (init_hr == S_OK || init_hr == S_FALSE);
  bool supported = false;
  HSTRING class_name = nullptr;
  const wchar_t* const kCls = RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession;
  if (SUCCEEDED(WindowsCreateString(kCls, static_cast<UINT32>(std::wcslen(kCls)), &class_name))) {
    IGraphicsCaptureSessionStatics* statics = nullptr;
    if (SUCCEEDED(RoGetActivationFactory(class_name, IID_PPV_ARGS(&statics))) && statics) {
      boolean ok = FALSE;
      if (SUCCEEDED(statics->IsSupported(&ok))) supported = (ok != FALSE);
      statics->Release();
    }
    WindowsDeleteString(class_name);
  }
  if (ro_owned) RoUninitialize();
  return supported;
}

bool isCurrentProcessWindow(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  return pid == GetCurrentProcessId();
}

std::string currentSelfExeLower() {
  wchar_t buf[MAX_PATH * 2]{};
  const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  return n > 0 ? canonicalizePathKey(utf::wideToUtf8(std::wstring_view(buf, n))) : std::string{};
}

struct InstalledAppRaw {
  std::string name;
  std::string aumid;
  std::string resolved_exe;
};

// 缓存 shell:AppsFolder 已安装应用列表（15 秒 TTL），运行中窗口始终实时枚举，避免 list_apps/get_app 每次重复扫盘 300ms
std::vector<InstalledAppRaw> queryInstalledAppsCached() {
  static std::mutex s_mu;
  static std::chrono::steady_clock::time_point s_at{};
  static std::vector<InstalledAppRaw> s_cache;

  const auto now = std::chrono::steady_clock::now();
  {
    std::scoped_lock lk(s_mu);
    if (!s_cache.empty() && (now - s_at) < std::chrono::seconds(15)) {
      return s_cache;
    }
  }

  ScopedComSta com;
  std::vector<InstalledAppRaw> fresh;
  std::unordered_map<std::string, std::filesystem::path> folder_cache;
  IShellItem* apps_folder = nullptr;
  if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&apps_folder))) &&
      apps_folder) {
    IEnumShellItems* enumerator = nullptr;
    if (SUCCEEDED(apps_folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&enumerator))) && enumerator) {
      IShellItem* item = nullptr;
      ULONG fetched = 0;
      int cap = 0;
      while (cap++ < 500 && enumerator->Next(1, &item, &fetched) == S_OK && fetched == 1 && item) {
        InstalledAppRaw row;
        PWSTR disp = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &disp)) && disp) {
          row.name = utf::wideToUtf8(disp);
          CoTaskMemFree(disp);
        }
        IShellItem2* item2 = nullptr;
        if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&item2))) && item2) {
          PWSTR aid = nullptr;
          if (SUCCEEDED(item2->GetString(PKEY_AppUserModel_ID, &aid)) && aid) {
            row.aumid = utf::wideToUtf8(aid);
            CoTaskMemFree(aid);
          }
          item2->Release();
        }
        item->Release();
        if (row.aumid.empty() || row.name.empty()) continue;
        row.resolved_exe = resolveKnownFolderAumidExe(row.aumid, &folder_cache);
        fresh.push_back(std::move(row));
      }
      enumerator->Release();
    }
    apps_folder->Release();
  }

  std::scoped_lock lk(s_mu);
  s_cache = fresh;
  s_at = std::chrono::steady_clock::now();
  return fresh;
}

}  // namespace

CuaEnvStatus queryNativeEnvStatus() {
  // 2 秒 TTL 缓存：保持桌面锁屏/多屏变化实时可见，同时避免 UI 重绘每帧触发 42ms WinRT 激活导致掉帧
  static std::mutex s_mu;
  static std::chrono::steady_clock::time_point s_at{};
  static bool s_has = false;
  static CuaEnvStatus s_cached;
  static const bool s_wgc_ok = checkWgcSupported();
  static const bool s_elev = isProcessElevated(GetCurrentProcess());

  const auto now = std::chrono::steady_clock::now();
  {
    std::scoped_lock lk(s_mu);
    // 仅缓存桌面已就绪态；锁屏/登录切换期的短暂 false 不缓存，便于解锁后立即恢复
    if (s_has && s_cached.desktop_interactive && (now - s_at) < std::chrono::seconds(2)) {
      return s_cached;
    }
  }

  CuaEnvStatus st;
  HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
  if (desk) {
    wchar_t name[128]{};
    DWORD needed = 0;
    if (GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed)) {
      st.desktop_interactive = (toLowerAscii(utf::wideToUtf8(name)) == "default");
    }
    CloseDesktop(desk);
  }
  st.wgc_available = s_wgc_ok;
  st.uia_available = true;
  st.process_elevated = s_elev;
  st.virtual_w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  st.virtual_h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  st.monitor_count = GetSystemMetrics(SM_CMONITORS);

  std::scoped_lock lk(s_mu);
  s_cached = st;
  s_at = now;
  s_has = true;
  return st;
}

Result<void> requireInteractiveDesktop() {
  HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS);
  if (!desk) {
    return Error::make(ErrorDomain::Sandbox, "SESSION_LOCKED",
                       "Interactive desktop session is locked or unavailable");
  }
  wchar_t name[128]{};
  DWORD needed = 0;
  bool is_default = false;
  if (GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed)) {
    is_default = (toLowerAscii(utf::wideToUtf8(name)) == "default");
  }
  CloseDesktop(desk);
  if (!is_default) {
    return Error::make(ErrorDomain::Sandbox, "SESSION_LOCKED",
                       "Desktop is currently on a secure/lock screen (non-Default desktop)");
  }
  return Result<void>::success();
}

Result<void> checkNotBlockedWindow(const CuaWindowInfo& win, const std::vector<std::string>& blocked_apps) {
  if (win.pid == GetCurrentProcessId()) {
    return Error::make(ErrorDomain::Sandbox, "SELF_CONTROL_FORBIDDEN",
                       "Controlling the DSH desktop window itself is forbidden");
  }
  if (!blocked_apps.empty()) {
    // 提权窗口无法读取 exe 路径且配置了黑名单时保守拒绝，防止绕过按进程名的黑名单
    if (win.elevated && win.exe_path.empty()) {
      return Error::make(ErrorDomain::Sandbox, "ELEVATION_REQUIRED",
                         "Cannot verify executable identity of elevated window against blocked_apps");
    }
    const std::string hay = win.exe_name + " " + win.exe_path + " " + win.app_id + " " + win.title;
    if (matchesBlockedKeywords(hay, blocked_apps)) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Window is blocked by computer-use blocked_apps policy: " + win.title);
    }
  }
  return Result<void>::success();
}

Result<void> checkNotBlockedWindowHwnd(uintptr_t hwnd_val, const std::vector<std::string>& blocked_apps) {
  if (hwnd_val == 0) return Result<void>::success();
  HWND hwnd = reinterpret_cast<HWND>(hwnd_val);
  if (!IsWindow(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Target window no longer exists");
  }
  return checkNotBlockedWindow(inspectWindow(hwnd), blocked_apps);
}

std::vector<CuaAppInfo> listDesktopApps(const std::vector<std::string>& blocked_apps) {
  ScopedComSta com;
  const std::string self_exe = currentSelfExeLower();
  std::unordered_map<std::string, CuaAppInfo> by_id;

  // 1) 枚举当前运行中的顶层窗口应用（硬排除当前 DSH 进程）
  struct EnumCtx {
    std::unordered_map<std::string, CuaAppInfo>* map;
    const std::vector<std::string>* blocked;
    const std::string* self_exe;
  } ectx{&by_id, &blocked_apps, &self_exe};

  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (!isTopLevelCandidateWindow(hwnd) || isCurrentProcessWindow(hwnd)) return TRUE;
        CuaWindowInfo w = inspectWindow(hwnd);
        if (w.title.empty() && w.exe_name.empty()) return TRUE;
        if (!c->self_exe->empty() && canonicalizePathKey(w.exe_path) == *c->self_exe) return TRUE;
        const std::string hay = w.exe_name + " " + w.exe_path + " " + w.app_id + " " + w.title;
        if (matchesBlockedKeywords(hay, *c->blocked)) return TRUE;

        auto& app = (*c->map)[w.app_id];
        if (app.app_id.empty()) {
          app.app_id = w.app_id;
          app.exe_path = w.exe_path;
          if (w.app_id.starts_with("aumid:")) app.aumid = w.app_id.substr(6);
          app.display_name = !w.exe_name.empty() ? w.exe_name : w.title;
        }
        app.running = true;
        ++app.window_count;
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&ectx));

  // 2) 合并 shell:AppsFolder 已安装应用清单（15s TTL 缓存 + 实时过滤黑名单与自身进程）
  const auto installed = queryInstalledAppsCached();
  for (const auto& row : installed) {
    if (!row.resolved_exe.empty() && !self_exe.empty() && canonicalizePathKey(row.resolved_exe) == self_exe) continue;
    if (matchesBlockedKeywords(row.name + " " + row.aumid + " " + row.resolved_exe, blocked_apps)) continue;

    // 传统 Win32 开始菜单项统一归并为 exe: 身份，避免与运行中窗口分裂成两个应用并导致重复授权
    const std::string key = !row.resolved_exe.empty()
                                ? ("exe:" + canonicalizePathKey(row.resolved_exe))
                                : ("aumid:" + toLowerAscii(row.aumid));
    auto it = by_id.find(key);
    if (it == by_id.end()) {
      CuaAppInfo info;
      info.app_id = key;
      info.display_name = row.name;
      if (!row.resolved_exe.empty()) info.exe_path = row.resolved_exe;
      else info.aumid = row.aumid;
      by_id.emplace(key, std::move(info));
    } else {
      if (it->second.display_name.empty() || it->second.display_name == it->second.exe_path ||
          toLowerAscii(it->second.display_name).ends_with(".exe")) {
        it->second.display_name = row.name;
      }
      if (!row.resolved_exe.empty() && it->second.exe_path.empty()) it->second.exe_path = row.resolved_exe;
      else if (row.resolved_exe.empty() && it->second.aumid.empty()) it->second.aumid = row.aumid;
    }
  }

  std::vector<CuaAppInfo> out;
  out.reserve(by_id.size());
  for (auto& [_, a] : by_id) out.push_back(std::move(a));
  std::sort(out.begin(), out.end(), [](const CuaAppInfo& a, const CuaAppInfo& b) {
    if (a.running != b.running) return a.running > b.running;
    return toLowerAscii(a.display_name) < toLowerAscii(b.display_name);
  });
  return out;
}

Result<std::vector<CuaAppInfo>> findDesktopApps(std::string_view query,
                                                const std::vector<std::string>& blocked_apps,
                                                int max_matches) {
  const int eff_max = std::clamp(max_matches, 1, 200);
  // 契约：空/null 列出全部且不受 max 限制；空白 query 拒绝；非空 query 原样匹配不 trim
  const std::string raw_arg(query);
  if (!raw_arg.empty() &&
      std::all_of(raw_arg.begin(), raw_arg.end(), [](unsigned char c) { return std::isspace(c) != 0; })) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                       "query must not be whitespace-only; pass an empty string or null to list all applications");
  }
  std::string raw = raw_arg;
  if (const std::string expanded = resolveKnownFolderAumidExe(raw); !expanded.empty()) {
    raw = expanded;
  }
  const auto all = listDesktopApps(blocked_apps);
  std::vector<CuaAppInfo> matches;
  if (raw.empty()) {
    matches = all;
  } else {
    const std::string low = toLowerAscii(raw);
    const std::string canon_path = canonicalizePathKey(raw);
    std::vector<CuaAppInfo> exact;
    std::vector<CuaAppInfo> partial;
    for (const auto& a : all) {
      const std::string fname = pathFilenameUtf8Lower(a.exe_path);
      const std::string dlow = toLowerAscii(a.display_name);
      const std::string alow = toLowerAscii(a.aumid);
      const std::string elow = toLowerAscii(a.exe_path);
      if (low == a.app_id || (!alow.empty() && low == alow) ||
          (!a.exe_path.empty() && canon_path == canonicalizePathKey(a.exe_path)) ||
          dlow == low || (!fname.empty() && fname == low)) {
        exact.push_back(a);
      } else if (dlow.find(low) != std::string::npos || elow.find(low) != std::string::npos ||
                 alow.find(low) != std::string::npos) {
        partial.push_back(a);
      }
    }
    matches = std::move(exact);
    matches.insert(matches.end(), std::make_move_iterator(partial.begin()), std::make_move_iterator(partial.end()));
  }
  if (matches.empty() && !raw.empty()) {
    std::error_code ec;
    const std::filesystem::path p(utf::utf8ToWide(raw));
    if (p.is_absolute() && std::filesystem::is_regular_file(p, ec) && pathExtUtf8Lower(p) == ".exe") {
      const std::string norm = utf::wideToUtf8(std::filesystem::weakly_canonical(p, ec).wstring());
      if (canonicalizePathKey(norm) != currentSelfExeLower() && !matchesBlockedKeywords(norm, blocked_apps)) {
        CuaAppInfo info;
        info.app_id = "exe:" + canonicalizePathKey(norm);
        info.exe_path = norm;
        info.display_name = utf::wideToUtf8(p.filename().wstring());
        matches.push_back(std::move(info));
      }
    }
  }
  if (!raw.empty() && static_cast<int>(matches.size()) > eff_max) {
    std::string preview;
    const size_t show = std::min<size_t>(matches.size(), 10u);
    for (size_t i = 0; i < show; ++i) {
      if (i > 0) preview += ", ";
      preview += matches[i].display_name;
    }
    return Error::make(ErrorDomain::Tool, "AMBIGUOUS_APP",
                       "Query '" + raw + "' matched " + std::to_string(matches.size()) +
                           " apps (limit " + std::to_string(eff_max) + "). Candidates: " + preview +
                           ". Refine query to narrow results.");
  }
  return matches;
}

Result<CuaAppInfo> resolveDesktopApp(std::string_view selector, const std::vector<std::string>& blocked_apps) {
  std::string raw = trimAscii(selector);
  if (raw.empty()) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "selector is required");
  if (const std::string expanded = resolveKnownFolderAumidExe(raw); !expanded.empty()) raw = expanded;
  const std::string low = toLowerAscii(raw);
  const std::string canon_path = canonicalizePathKey(raw);
  const std::string self_exe = currentSelfExeLower();
  const std::string self_name = pathFilenameUtf8Lower(self_exe);
  if (!self_exe.empty() &&
      (canon_path == self_exe || (!self_name.empty() && low == self_name) ||
       low == "dsh_desktop.exe" || low == "deepseek harness")) {
    return Error::make(ErrorDomain::Sandbox, "SELF_CONTROL_FORBIDDEN",
                       "Controlling the DSH desktop application itself is forbidden");
  }
  if (matchesBlockedKeywords(raw, blocked_apps)) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "Application selector is blocked by blocked_apps policy");
  }
  const auto apps = listDesktopApps({});
  const auto checkBlocked = [&](const CuaAppInfo& a) -> Result<CuaAppInfo> {
    const std::string hay = a.display_name + " " + a.exe_path + " " + a.aumid + " " + a.app_id;
    if (matchesBlockedKeywords(hay, blocked_apps)) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Application '" + a.display_name + "' is blocked by blocked_apps policy");
    }
    return a;
  };
  for (const auto& a : apps) {
    if (low == a.app_id || (!a.aumid.empty() && low == toLowerAscii(a.aumid)) ||
        (!a.exe_path.empty() && canon_path == canonicalizePathKey(a.exe_path))) {
      return checkBlocked(a);
    }
  }
  for (const auto& a : apps) {
    const std::string fname = pathFilenameUtf8Lower(a.exe_path);
    if (toLowerAscii(a.display_name) == low || (!fname.empty() && fname == low)) return checkBlocked(a);
  }
  std::vector<const CuaAppInfo*> partial;
  for (const auto& a : apps) {
    if (toLowerAscii(a.display_name).find(low) != std::string::npos ||
        toLowerAscii(a.exe_path).find(low) != std::string::npos ||
        (!a.aumid.empty() && toLowerAscii(a.aumid).find(low) != std::string::npos)) {
      partial.push_back(&a);
    }
  }
  if (partial.size() == 1) return checkBlocked(*partial.front());
  if (partial.size() > 1) {
    std::string preview;
    const size_t show = std::min<size_t>(partial.size(), 10u);
    for (size_t i = 0; i < show; ++i) {
      if (i > 0) preview += ", ";
      preview += partial[i]->display_name + " (" + partial[i]->app_id + ")";
    }
    return Error::make(ErrorDomain::Tool, "AMBIGUOUS_APP",
                       "Selector '" + raw + "' is ambiguous: matched " + std::to_string(partial.size()) +
                           " apps. Candidates: " + preview +
                           ". Refine the selector to an exact app_id, display name, AUMID or executable path.");
  }
  std::error_code ec;
  const std::filesystem::path p(utf::utf8ToWide(raw));
  if (p.is_absolute() && std::filesystem::is_regular_file(p, ec) && pathExtUtf8Lower(p) == ".exe") {
    const std::string norm = utf::wideToUtf8(std::filesystem::weakly_canonical(p, ec).wstring());
    if (canonicalizePathKey(norm) == self_exe) {
      return Error::make(ErrorDomain::Sandbox, "SELF_CONTROL_FORBIDDEN",
                         "Controlling the DSH desktop application itself is forbidden");
    }
    if (matchesBlockedKeywords(norm, blocked_apps)) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Executable is blocked by blocked_apps policy");
    }
    CuaAppInfo info;
    info.app_id = "exe:" + canonicalizePathKey(norm);
    info.exe_path = norm;
    info.display_name = utf::wideToUtf8(p.filename().wstring());
    return info;
  }
  return Error::make(ErrorDomain::Tool, "APP_NOT_FOUND",
                     "No matching desktop application found for selector: " + raw +
                         " (call list_apps to inspect valid selectors)");
}

Result<CuaAppInfo> launchDesktopApp(const CuaAppInfo& app, int64_t timeout_ms, std::stop_token stop) {
  if (auto desk = requireInteractiveDesktop(); !desk) return desk.error();
  ScopedComSta com;

  std::wstring target;
  std::wstring work_dir;
  if (!app.aumid.empty()) {
    target = L"shell:AppsFolder\\" + utf::utf8ToWide(app.aumid);
  } else if (!app.exe_path.empty()) {
    target = utf::utf8ToWide(app.exe_path);
    const std::filesystem::path exe_p(target);
    if (exe_p.is_absolute() && exe_p.has_parent_path()) {
      work_dir = exe_p.parent_path().wstring();
    }
  } else {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Application has neither AUMID nor executable path");
  }

  // 统一通过 ShellExecuteExW 以 SW_SHOWNOACTIVATE 无 UI 方式启动，避免强行激活抢占前台且严禁命令行参数
  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
  sei.lpVerb = L"open";
  sei.lpFile = target.c_str();
  sei.lpParameters = nullptr;
  sei.lpDirectory = work_dir.empty() ? nullptr : work_dir.c_str();
  sei.nShow = SW_SHOWNOACTIVATE;
  if (!ShellExecuteExW(&sei)) {
    return Error::make(ErrorDomain::Tool, "LAUNCH_FAILED",
                       "ShellExecuteExW failed (err=" + std::to_string(GetLastError()) + ")");
  }
  if (sei.hProcess) {
    launchedProcessTracker().recordHandle(app.app_id, sei.hProcess);
  }

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::clamp<int64_t>(timeout_ms, 1000, 30'000));
  while (std::chrono::steady_clock::now() < deadline) {
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Launch cancelled");
    auto wins = listAppWindows(app.app_id);
    if (!wins.empty()) {
      CuaAppInfo updated = app;
      updated.running = true;
      updated.window_count = static_cast<int>(wins.size());
      return updated;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }
  const auto final_wins = listAppWindows(app.app_id);
  CuaAppInfo updated = app;
  updated.running = !final_wins.empty();
  updated.window_count = static_cast<int>(final_wins.size());
  return updated;
}

std::vector<CuaWindowInfo> listAppWindows(std::string_view app_id) {
  struct Ctx {
    std::string target_id;
    std::string target_exe;
    std::vector<CuaWindowInfo> out;
  } ctx{std::string(app_id), app_id.starts_with("exe:") ? std::string(app_id.substr(4)) : std::string{}, {}};

  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (!isTopLevelCandidateWindow(hwnd) || isCurrentProcessWindow(hwnd)) return TRUE;
        CuaWindowInfo w = inspectWindow(hwnd);
        const bool match = (w.app_id == c->target_id) ||
                           (!c->target_exe.empty() && canonicalizePathKey(w.exe_path) == c->target_exe) ||
                           launchedProcessTracker().ownsPid(c->target_id, w.pid);
        if (match) c->out.push_back(std::move(w));
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&ctx));
  std::sort(ctx.out.begin(), ctx.out.end(), [](const CuaWindowInfo& a, const CuaWindowInfo& b) {
    const bool at = !a.title.empty(), bt = !b.title.empty();
    if (at != bt) return at > bt;
    if (a.foreground != b.foreground) return a.foreground > b.foreground;
    return static_cast<int64_t>(a.width) * a.height > static_cast<int64_t>(b.width) * b.height;
  });
  return ctx.out;
}

Result<CuaWindowInfo> resolveAppWindow(std::string_view app_id, std::string_view window_id) {
  if (!window_id.empty()) {
    auto hv = parseHwndId(window_id);
    if (!hv) {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Invalid window_id: " + std::string(window_id));
    }
    HWND hwnd = reinterpret_cast<HWND>(*hv);
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || !isTopLevelCandidateWindow(hwnd)) {
      return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Window no longer exists or is not an eligible top-level window");
    }
    if (isCurrentProcessWindow(hwnd)) {
      return Error::make(ErrorDomain::Sandbox, "SELF_CONTROL_FORBIDDEN",
                         "Controlling the DSH desktop window itself is forbidden");
    }
    CuaWindowInfo info = inspectWindow(hwnd);
    const std::string target_exe = app_id.starts_with("exe:") ? std::string(app_id.substr(4)) : std::string{};
    const bool belongs = (info.app_id == app_id) ||
                         (!target_exe.empty() && canonicalizePathKey(info.exe_path) == target_exe) ||
                         launchedProcessTracker().ownsPid(app_id, info.pid);
    if (!belongs) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Window does not belong to the authorized application");
    }
    return info;
  }
  auto wins = listAppWindows(app_id);
  if (wins.empty()) {
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND",
                       "Application has no visible windows (call launch_app or show first)");
  }
  for (const auto& w : wins) {
    if (w.foreground) return w;
  }
  return wins.front();
}

Result<CuaWindowInfo> activateAppWindow(const CuaWindowInfo& win) {
  if (auto desk = requireInteractiveDesktop(); !desk) return desk.error();
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  if (!IsWindow(hwnd)) return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Window no longer exists");
  if (IsIconic(hwnd)) {
    ShowWindowAsync(hwnd, SW_RESTORE);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
  }
  BringWindowToTop(hwnd);
  SetForegroundWindow(hwnd);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CuaWindowInfo after = inspectWindow(hwnd);
  HWND fg = GetForegroundWindow();
  if (fg != hwnd && GetAncestor(fg, GA_ROOT) != hwnd) {
    return Error::make(ErrorDomain::Tool, "FOREGROUND_DENIED",
                       "Windows denied foreground activation for target window");
  }
  after.foreground = true;
  return after;
}

Result<CuaWindowInfo> showAppWindow(const CuaWindowInfo& win) {
  if (auto desk = requireInteractiveDesktop(); !desk) return desk.error();
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  if (!IsWindow(hwnd)) return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Window no longer exists");
  ShowWindowAsync(hwnd, IsIconic(hwnd) ? SW_SHOWNOACTIVATE : SW_SHOWNA);
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  return inspectWindow(hwnd);
}

Result<CuaWindowInfo> requireWindowForeground(const CuaWindowInfo& win) {
  if (auto desk = requireInteractiveDesktop(); !desk) return desk.error();
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  if (!IsWindow(hwnd)) return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Window no longer exists");
  if (IsIconic(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_MINIMIZED", "Target window is minimized; call activate first");
  }
  HWND fg = GetForegroundWindow();
  if (!fg || (fg != hwnd && GetAncestor(fg, GA_ROOT) != hwnd)) {
    return Error::make(ErrorDomain::Tool, "FOREGROUND_REQUIRED",
                       "Target window is not in the foreground; call activate explicitly before sending input");
  }
  return inspectWindow(hwnd);
}

Result<void> requireWindowControllable(uintptr_t hwnd_val) {
  HWND hwnd = reinterpret_cast<HWND>(hwnd_val);
  if (!hwnd || !IsWindow(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Target window no longer exists");
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0) {
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Target window process is unavailable");
  }
  if (pid == GetCurrentProcessId()) {
    return Error::make(ErrorDomain::Sandbox, "SELF_CONTROL_FORBIDDEN",
                       "Controlling the DSH desktop window itself is forbidden");
  }

  const auto& self = selfProcessIntegrity();
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) {
    const DWORD err = GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
      return Error::make(ErrorDomain::Sandbox, "PERMISSION_DENIED",
                         "Target window runs at a higher privilege/integrity level (UIPI); only read-only inspection and screenshots are permitted");
    }
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND",
                       "Target window process could not be opened (err=" + std::to_string(err) + ")");
  }
  const ProcessIntegrityInfo target = queryProcessIntegrity(proc);
  CloseHandle(proc);

  if (!self.query_ok || !target.query_ok) {
    return Error::make(ErrorDomain::Sandbox, "PERMISSION_DENIED",
                       "Cannot verify Windows process integrity level (UIPI); only read-only inspection and screenshots are permitted");
  }
  if (target.integrity_rid > self.integrity_rid ||
      (target.integrity_rid == self.integrity_rid && target.ui_access && !self.ui_access)) {
    return Error::make(ErrorDomain::Sandbox, "PERMISSION_DENIED",
                       "Target window runs at a higher privilege or UIAccess level (UIPI); only read-only inspection and screenshots are permitted");
  }
  return Result<void>::success();
}

Result<void> requirePointUnobscured(const CuaWindowInfo& win, int screen_x, int screen_y) {
  HWND target = reinterpret_cast<HWND>(win.hwnd_val);
  POINT pt{screen_x, screen_y};
  HWND hit = WindowFromPoint(pt);
  if (!hit) {
    return Error::make(ErrorDomain::Tool, "WINDOW_OBSCURED", "Target point is outside any visible window");
  }
  HWND root = GetAncestor(hit, GA_ROOT);
  if (hit != target && root != target) {
    return Error::make(ErrorDomain::Tool, "WINDOW_OBSCURED",
                       "Target coordinates are obscured by another window");
  }
  return Result<void>::success();
}

#else

CuaEnvStatus queryNativeEnvStatus() { return {}; }
Result<void> requireInteractiveDesktop() { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<void> checkNotBlockedWindow(const CuaWindowInfo&, const std::vector<std::string>&) { return Result<void>::success(); }
Result<void> checkNotBlockedWindowHwnd(uintptr_t, const std::vector<std::string>&) { return Result<void>::success(); }
std::vector<CuaAppInfo> listDesktopApps(const std::vector<std::string>&) { return {}; }
Result<std::vector<CuaAppInfo>> findDesktopApps(std::string_view, const std::vector<std::string>&, int) {
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
}
Result<CuaAppInfo> resolveDesktopApp(std::string_view, const std::vector<std::string>&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaAppInfo> launchDesktopApp(const CuaAppInfo&, int64_t, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
std::vector<CuaWindowInfo> listAppWindows(std::string_view) { return {}; }
Result<CuaWindowInfo> resolveAppWindow(std::string_view, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaWindowInfo> activateAppWindow(const CuaWindowInfo&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaWindowInfo> showAppWindow(const CuaWindowInfo&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaWindowInfo> requireWindowForeground(const CuaWindowInfo&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<void> requireWindowControllable(uintptr_t) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<void> requirePointUnobscured(const CuaWindowInfo&, int, int) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }

#endif

}  // namespace dsh::plugin::cua
