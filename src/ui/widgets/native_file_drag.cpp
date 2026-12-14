#include "ui/widgets/native_file_drag.h"

#include "base/crypto.h"
#include "base/utf.h"

#include <cmath>
#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#endif

namespace dsh::ui {

namespace {

#ifdef _WIN32
class WinOleDropSource final : public IDropSource {
public:
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropSource) {
      *ppv = static_cast<IDropSource*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(InterlockedIncrement(&ref_count_));
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const LONG next = InterlockedDecrement(&ref_count_);
    if (next == 0) delete this;
    return static_cast<ULONG>(next);
  }

  HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape_pressed, DWORD key_state) override {
    if (escape_pressed) return DRAGDROP_S_CANCEL;
    if ((key_state & MK_LBUTTON) == 0) return DRAGDROP_S_DROP;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
    return DRAGDROP_S_USEDEFAULTCURSORS;
  }

private:
  LONG ref_count_ = 1;
};

struct PidlGuard {
  LPITEMIDLIST pidl = nullptr;
  ~PidlGuard() {
    if (pidl) CoTaskMemFree(pidl);
  }
};

std::wstring sanitizeExportFilename(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size());
  for (wchar_t ch : raw) {
    if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
        ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
      out.push_back(L'_');
    } else {
      out.push_back(ch);
    }
  }
  while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
  return out;
}

std::filesystem::path resolveDragPayloadPath(const std::filesystem::path& src,
                                             std::wstring_view preferred_name) {
  if (preferred_name.empty()) return src;
  const std::wstring clean_name = sanitizeExportFilename(preferred_name);
  if (clean_name.empty() || clean_name == src.filename().wstring()) return src;

  std::error_code ec;
  const auto export_root = std::filesystem::temp_directory_path(ec) / L"dsh-drag-export";
  if (ec) return src;
  std::filesystem::remove_all(export_root, ec);
  ec.clear();
  const auto slot = export_root / utf::utf8ToWide(crypto::randomUuidV4().substr(0, 8));
  std::filesystem::create_directories(slot, ec);
  if (ec) return src;

  const auto dst = slot / clean_name;
  std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
  return ec ? src : dst;
}
#endif

}  // namespace

bool exceedsSystemDragThreshold(float dx, float dy) noexcept {
#ifdef _WIN32
  const float tx = static_cast<float>(std::max(4, GetSystemMetrics(SM_CXDRAG)));
  const float ty = static_cast<float>(std::max(4, GetSystemMetrics(SM_CYDRAG)));
  return std::abs(dx) >= tx || std::abs(dy) >= ty;
#else
  return std::abs(dx) >= 6.f || std::abs(dy) >= 6.f;
#endif
}

bool startNativeFileDrag(std::wstring_view file_path, std::wstring_view preferred_name) {
#ifdef _WIN32
  if (file_path.empty()) return false;
  std::error_code ec;
  std::filesystem::path src = std::filesystem::path(file_path);
  if (!std::filesystem::exists(src, ec) || ec) return false;

  const std::filesystem::path payload = resolveDragPayloadPath(src, preferred_name);
  wchar_t full_buf[MAX_PATH * 4]{};
  const DWORD n = GetFullPathNameW(payload.c_str(), static_cast<DWORD>(std::size(full_buf)), full_buf, nullptr);
  if (n == 0 || n >= std::size(full_buf)) return false;

  const HRESULT ole_hr = OleInitialize(nullptr);
  if (ole_hr != S_OK && ole_hr != S_FALSE) return false;
  struct OleInitGuard {
    ~OleInitGuard() { OleUninitialize(); }
  } ole_guard;

  PidlGuard full_pidl;
  if (FAILED(SHParseDisplayName(full_buf, nullptr, &full_pidl.pidl, 0, nullptr)) || !full_pidl.pidl) {
    return false;
  }

  IShellFolder* parent_folder = nullptr;
  PCUITEMID_CHILD child_item = nullptr;
  if (FAILED(SHBindToParent(full_pidl.pidl, IID_PPV_ARGS(&parent_folder), &child_item)) || !parent_folder) {
    return false;
  }

  IDataObject* data_obj = nullptr;
  const HRESULT dobj_hr = SHCreateDataObject(nullptr, 1, &child_item, nullptr, IID_PPV_ARGS(&data_obj));
  parent_folder->Release();
  if (FAILED(dobj_hr) || !data_obj) return false;

  // 进入 OLE 模态拖拽循环前释放当前窗口鼠标捕获，避免阻塞循环结束后 UI 状态卡死
  ReleaseCapture();
  auto* drop_src = new WinOleDropSource();
  DWORD effect = DROPEFFECT_NONE;
  const HRESULT drag_hr = DoDragDrop(data_obj, drop_src, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
  drop_src->Release();
  data_obj->Release();
  return drag_hr == DRAGDROP_S_DROP;
#else
  (void)file_path;
  (void)preferred_name;
  return false;
#endif
}

}  // namespace dsh::ui
