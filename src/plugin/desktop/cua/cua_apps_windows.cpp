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

  void recordPid(const std::string& app_id, DWORD pid) {
    if (app_id.empty() || pid == 0) return;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) recordHandle(app_id, h);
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

bool isProcessElevated(HANDLE proc_handle) {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(proc_handle, TOKEN_QUERY, &tok) || !tok) return false;
  TOKEN_ELEVATION elev{};
  DWORD sz = 0;
  const bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz) != FALSE;
  CloseHandle(tok);
  return ok && elev.TokenIsElevated != 0;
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
  if (std::filesystem::is_regular_file(full, ec) && toLowerAscii(full.extension().string()) == ".exe") {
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

bool isWindowsSandboxInstalled() {
  wchar_t sys_dir[MAX_PATH]{};
  const UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  std::error_code ec;
  return std::filesystem::is_regular_file(std::filesystem::path(sys_dir) / L"WindowsSandbox.exe", ec);
}

CuaEnvStatus queryNativeEnvStatus() {
  // 2 秒 TTL 缓存：保持桌面锁屏/多屏变化实时可见，同时避免 UI 重绘每帧触发 42ms WinRT 激活导致掉帧
  static std::mutex s_mu;
  static std::chrono::steady_clock::time_point s_at{};
  static bool s_has = false;
  static CuaEnvStatus s_cached;
  static const bool s_wgc_ok = checkWgcSupported();
  static const bool s_elev = isProcessElevated(GetCurrentProcess());
  static const bool s_sbx_ok = isWindowsSandboxInstalled();

  const auto now = std::chrono::steady_clock::now();
  {
    std::scoped_lock lk(s_mu);
    if (s_has && (now - s_at) < std::chrono::seconds(2)) {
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
  st.sandbox_feature_available = s_sbx_ok;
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

Result<CuaAppInfo> resolveDesktopApp(std::string_view selector, const std::vector<std::string>& blocked_apps) {
  std::string raw = trimAscii(selector);
  if (raw.empty()) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "selector is required");
  }
  if (const std::string expanded = resolveKnownFolderAumidExe(raw); !expanded.empty()) {
    raw = expanded;
  }
  const std::string low = toLowerAscii(raw);
  const std::string canon_path = canonicalizePathKey(raw);
  const std::string self_exe = currentSelfExeLower();
  std::string self_name;
  if (!self_exe.empty()) {
    self_name = toLowerAscii(std::filesystem::path(utf::utf8ToWide(self_exe)).filename().string());
  }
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

  // 枚举全量应用再做黑名单判定，避免被拦截应用误报为 APP_NOT_FOUND
  const auto apps = listDesktopApps({});
  const auto checkBlocked = [&](const CuaAppInfo& a) -> Result<CuaAppInfo> {
    const std::string hay = a.display_name + " " + a.exe_path + " " + a.aumid + " " + a.app_id;
    if (matchesBlockedKeywords(hay, blocked_apps)) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Application '" + a.display_name + "' is blocked by blocked_apps policy");
    }
    return a;
  };
  // 1) 精确匹配 app_id / aumid / exe_path
  for (const auto& a : apps) {
    if (low == a.app_id || (!a.aumid.empty() && low == toLowerAscii(a.aumid)) ||
        (!a.exe_path.empty() && canon_path == canonicalizePathKey(a.exe_path))) {
      return checkBlocked(a);
    }
  }
  // 2) 按展示名或进程文件名模糊匹配（优先运行中应用）
  for (const auto& a : apps) {
    std::string fname;
    if (!a.exe_path.empty()) fname = toLowerAscii(std::filesystem::path(utf::utf8ToWide(a.exe_path)).filename().string());
    if (toLowerAscii(a.display_name) == low || (!fname.empty() && fname == low)) {
      return checkBlocked(a);
    }
  }
  for (const auto& a : apps) {
    if (toLowerAscii(a.display_name).find(low) != std::string::npos ||
        toLowerAscii(a.exe_path).find(low) != std::string::npos) {
      return checkBlocked(a);
    }
  }
  // 3) 若传入了存在的绝对 .exe 路径，直接构造应用身份（禁止非 .exe 脚本防命令注入）
  std::error_code ec;
  const std::filesystem::path p(utf::utf8ToWide(raw));
  if (p.is_absolute() && std::filesystem::is_regular_file(p, ec) &&
      toLowerAscii(p.extension().string()) == ".exe") {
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

  bool launched_ok = false;
  if (!app.aumid.empty()) {
    // Windows 10/11 Store/UWP/MSIX 应用通过 IApplicationActivationManager 激活（无命令行参数，安全且可靠）
    IApplicationActivationManager* aam = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&aam));
    if (SUCCEEDED(hr) && aam) {
      const std::wstring aumid_w = utf::utf8ToWide(app.aumid);
      DWORD activated_pid = 0;
      hr = aam->ActivateApplication(aumid_w.c_str(), nullptr, AO_NONE, &activated_pid);
      aam->Release();
      if (SUCCEEDED(hr)) {
        launched_ok = true;
        launchedProcessTracker().recordPid(app.app_id, activated_pid);
      }
    }
  }

  if (!launched_ok) {
    std::wstring target;
    if (!app.aumid.empty()) {
      target = L"shell:AppsFolder\\" + utf::utf8ToWide(app.aumid);
    } else if (!app.exe_path.empty()) {
      target = utf::utf8ToWide(app.exe_path);
    } else {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Application has neither AUMID nor executable path");
    }
    // 通过 ShellExecuteExW 启动且严禁命令行参数，防止命令注入；保留进程句柄追踪子窗口归属
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = target.c_str();
    sei.lpParameters = nullptr;
    sei.nShow = SW_SHOWNOACTIVATE;
    if (!ShellExecuteExW(&sei)) {
      return Error::make(ErrorDomain::Tool, "LAUNCH_FAILED",
                         "ShellExecuteExW failed (err=" + std::to_string(GetLastError()) + ")");
    }
    if (sei.hProcess) {
      launchedProcessTracker().recordHandle(app.app_id, sei.hProcess);
    }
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
  CuaAppInfo updated = app;
  updated.running = !listAppWindows(app.app_id).empty();
  updated.window_count = static_cast<int>(listAppWindows(app.app_id).size());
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
    if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
      return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Window no longer exists or is hidden");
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
std::vector<CuaAppInfo> listDesktopApps(const std::vector<std::string>&) { return {}; }
Result<CuaAppInfo> resolveDesktopApp(std::string_view, const std::vector<std::string>&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaAppInfo> launchDesktopApp(const CuaAppInfo&, int64_t, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
std::vector<CuaWindowInfo> listAppWindows(std::string_view) { return {}; }
Result<CuaWindowInfo> resolveAppWindow(std::string_view, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaWindowInfo> activateAppWindow(const CuaWindowInfo&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaWindowInfo> showAppWindow(const CuaWindowInfo&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<CuaWindowInfo> requireWindowForeground(const CuaWindowInfo&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
bool isWindowsSandboxInstalled() { return false; }
Result<void> requirePointUnobscured(const CuaWindowInfo&, int, int) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }

#endif

// ---- CuaCoordTracker：严格绑定模型看到的截屏像素或窗口几何，尺寸/DPI 变化自动失效 ----

std::string CuaCoordTracker::makeKey(std::string_view session_id, std::string_view window_id) {
  return std::string(session_id) + "|" + std::string(window_id);
}

void CuaCoordTracker::observeWindow(std::string_view session_id, const CuaWindowInfo& win) {
  std::scoped_lock lk(mu_);
  const std::string key = makeKey(session_id, win.window_id);
  auto it = frames_.find(key);
  if (it != frames_.end() && it->second.width == win.width && it->second.height == win.height &&
      it->second.dpi == win.dpi) {
    it->second.left = win.left;
    it->second.top = win.top;
    return;
  }
  CuaCoordFrame f;
  f.window_id = win.window_id;
  f.left = win.left;
  f.top = win.top;
  f.width = win.width;
  f.height = win.height;
  f.dpi = win.dpi;
  frames_[key] = f;
}

void CuaCoordTracker::recordScreenshot(std::string_view session_id, const CuaWindowInfo& win, int img_w, int img_h) {
  std::scoped_lock lk(mu_);
  CuaCoordFrame f;
  f.window_id = win.window_id;
  f.left = win.left;
  f.top = win.top;
  f.width = win.width;
  f.height = win.height;
  f.dpi = win.dpi;
  f.has_image = (img_w > 0 && img_h > 0);
  f.img_w = img_w;
  f.img_h = img_h;
  frames_[makeKey(session_id, win.window_id)] = f;
}

Result<std::pair<int, int>> CuaCoordTracker::mapToDesktopPixel(std::string_view session_id,
                                                               const CuaWindowInfo& live_win,
                                                               double x,
                                                               double y,
                                                               bool relative) const {
  if (live_win.width <= 0 || live_win.height <= 0) {
    return Error::make(ErrorDomain::Tool, "WINDOW_MINIMIZED", "Target window has empty bounds");
  }
  if (relative) {
    if (x < 0.0 || x >= 1000.0 || y < 0.0 || y >= 1000.0) {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                         "Relative coordinates must be in [0, 999]");
    }
    const int lx = std::clamp<int>(static_cast<int>(std::lround((x / 1000.0) * live_win.width)), 0, live_win.width - 1);
    const int ly = std::clamp<int>(static_cast<int>(std::lround((y / 1000.0) * live_win.height)), 0, live_win.height - 1);
    return std::make_pair(live_win.left + lx, live_win.top + ly);
  }

  std::scoped_lock lk(mu_);
  auto it = frames_.find(makeKey(session_id, live_win.window_id));
  if (it == frames_.end() || !it->second.has_image || it->second.img_w <= 0 || it->second.img_h <= 0) {
    return Error::make(ErrorDomain::Tool, "SCREENSHOT_REQUIRED",
                       "Take a screenshot of this window first, or pass relative=true (0..999) or element_id");
  }
  const auto& f = it->second;
  if (f.width != live_win.width || f.height != live_win.height || f.dpi != live_win.dpi) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Window size or DPI changed since last screenshot; take a fresh screenshot first");
  }
  if (x < 0.0 || x >= static_cast<double>(f.img_w) || y < 0.0 || y >= static_cast<double>(f.img_h)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                       "Coordinates (" + std::to_string(static_cast<int>(x)) + "," +
                           std::to_string(static_cast<int>(y)) + ") out of screenshot bounds (" +
                           std::to_string(f.img_w) + "x" + std::to_string(f.img_h) + ")");
  }
  const int lx = std::clamp<int>(
      static_cast<int>(std::lround((x * static_cast<double>(live_win.width)) / static_cast<double>(f.img_w))),
      0, live_win.width - 1);
  const int ly = std::clamp<int>(
      static_cast<int>(std::lround((y * static_cast<double>(live_win.height)) / static_cast<double>(f.img_h))),
      0, live_win.height - 1);
  return std::make_pair(live_win.left + lx, live_win.top + ly);
}

void CuaCoordTracker::clearSession(std::string_view session_id) {
  std::scoped_lock lk(mu_);
  const std::string prefix = std::string(session_id) + "|";
  for (auto it = frames_.begin(); it != frames_.end();) {
    if (it->first.starts_with(prefix)) it = frames_.erase(it);
    else ++it;
  }
}

}  // namespace dsh::plugin::cua
