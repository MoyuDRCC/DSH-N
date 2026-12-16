// AppController 剪贴板图像读写（WIC）、引用胶囊与顶层模态关闭辅助
#include "ui/state/app_controller.h"

#include "compat/paths.h"
#include "ui/state/connectors_controller.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <wincodec.h>
#endif

namespace dsh::ui {

bool AppController::closeTopmostModal() {
  if (isUpdateDialogOpen()) { dismissUpdateDialog(); return true; }
  if (voice_onboarding_modal_open_) { dismissVoiceOnboardingModal(); return true; }
  if (ui_plugin_host_ && ui_plugin_host_->closeTopmostPluginModal()) return true;
  if (mcp_import_modal_open_) {
    // 导入进行中阻断关闭，避免绕过弹窗 beforeClose 锁闭保护
    if (mcp_import_busy_) return true;
    // 嵌套本地命令风险确认框叠放于导入弹窗之上，优先仅关闭顶层风险确认框
    if (mcp_import_risk_open_) {
      auto close_risk = std::move(mcp_import_risk_close_cb_);
      mcp_import_risk_open_ = false;
      if (close_risk) close_risk();
      else notifyUiChanged();
      return true;
    }
    setMcpImportModalOpen(false);
    return true;
  }
  if (shortcuts_modal_open_) { setShortcutsModalOpen(false); return true; }
  if (active_page_ == MainPage::Plugins && connectors_ctrl_) {
    // 仅在插件页生效：按覆盖层叠放顺序优先关闭最顶层的连接器模态（账号二次确认 > 安装向导 > 激活引导）
    if (connectors_ctrl_->pendingAccountConfirm().has_value()) {
      connectors_ctrl_->cancelAccountConfirm();
      return true;
    }
    if (connectors_ctrl_->isInstallWizardOpen()) {
      connectors_ctrl_->closeInstallWizard();
      return true;
    }
    if (connectors_ctrl_->isActivationModalVisible()) {
      connectors_ctrl_->clearActivationPrompt();
      return true;
    }
  }
  if (isChatImportModalOpen()) { closeChatImportModal(); return true; }
  if (pending_feedback_modal_.has_value()) { closeFeedbackDialog(); return true; }
  if (rename_modal_open_) { setRenameModalOpen(false); return true; }
  if (active_page_ == MainPage::Schedules &&
      (schedule_manual_create_open_ || !selected_schedule_id_.empty())) {
    schedule_manual_create_open_ = false;
    selected_schedule_id_.clear();
    notifyUiChanged();
    return true;
  }
  if (ssh_ws_modal_open_) { closeSshWorkspaceModal(); return true; }
  if (sidebar_action_modal_.kind != SidebarModalKind::None) { closeSidebarActionModal(); return true; }
  if (pending_team_disable_session_id_.has_value()) { cancelDisableTeamMode(); return true; }
  if (quit_confirm_open_) { cancelAppQuit(); return true; }
  if (isSignInModalOpen()) { closeAccountSignInModal(); return true; }
  if (isSignOutModalOpen()) { setSignOutModalOpen(false); return true; }
  if (settings_open_) { setSettingsOpen(false); return true; }
  return false;
}

void AppController::setPendingQuoteChip(std::wstring label, std::wstring content) {
  if (content.empty()) {
    pending_quote_chip_.reset();
  } else {
    pending_quote_chip_ = PendingQuoteChip{std::move(label), std::move(content)};
  }
  notifyUiChanged();
}

void AppController::clearPendingQuoteChip() {
  if (!pending_quote_chip_.has_value()) return;
  pending_quote_chip_.reset();
  notifyUiChanged();
}

void AppController::quoteTextToComposer(std::wstring_view text) {
  std::wstring normalized;
  normalized.reserve(text.size());
  for (wchar_t ch : text) {
    if (ch != L'\r') normalized.push_back(ch);
  }
  while (!normalized.empty() && (normalized.front() == L'\n' || normalized.front() == L' ')) {
    normalized.erase(normalized.begin());
  }
  while (!normalized.empty() && (normalized.back() == L'\n' || normalized.back() == L' ')) {
    normalized.pop_back();
  }
  if (normalized.empty()) return;

  if (normalized.size() > 600) {
    normalized.resize(600);
    normalized += L"…";
  }

  std::wstring preview_label = normalized;
  if (const size_t nl = preview_label.find(L'\n'); nl != std::wstring::npos) {
    preview_label.resize(nl);
  }
  if (preview_label.size() > 72) {
    preview_label.resize(72);
    preview_label += L"…";
  }
  pending_quote_chip_ = PendingQuoteChip{std::move(preview_label), std::move(normalized)};
  notifyUiChanged();
}

void AppController::copyImageToClipboard(std::wstring_view image_path) {
  if (image_path.empty()) return;
#ifdef _WIN32
  bool ok = false;
  const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool com_owned = SUCCEEDED(com_hr);
  IWICImagingFactory* factory = nullptr;
  IWICBitmapDecoder* decoder = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* conv = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&factory))) &&
      factory &&
      SUCCEEDED(factory->CreateDecoderFromFilename(std::wstring(image_path).c_str(), nullptr,
                                                   GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
      decoder &&
      SUCCEEDED(decoder->GetFrame(0, &frame)) && frame &&
      SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv &&
      SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                 nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
    UINT w = 0, h = 0;
    if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 16384 && h <= 16384) {
      const size_t stride = static_cast<size_t>(w) * 4u;
      const size_t img_bytes = stride * static_cast<size_t>(h);
      std::vector<uint8_t> top_down(img_bytes);
      if (SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(stride),
                                     static_cast<UINT>(img_bytes), top_down.data()))) {
        HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + img_bytes);
        if (hmem) {
          auto* dst = static_cast<uint8_t*>(GlobalLock(hmem));
          if (dst) {
            BITMAPINFOHEADER bih{};
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = static_cast<LONG>(w);
            bih.biHeight = static_cast<LONG>(h);  // bottom-up DIB
            bih.biPlanes = 1;
            bih.biBitCount = 32;
            bih.biCompression = BI_RGB;
            bih.biSizeImage = static_cast<DWORD>(img_bytes);
            std::memcpy(dst, &bih, sizeof(bih));
            uint8_t* px = dst + sizeof(bih);
            for (UINT y = 0; y < h; ++y) {
              std::memcpy(px + static_cast<size_t>(h - 1 - y) * stride,
                          top_down.data() + static_cast<size_t>(y) * stride, stride);
            }
            GlobalUnlock(hmem);
            if (OpenClipboard(nullptr)) {
              EmptyClipboard();
              if (SetClipboardData(CF_DIB, hmem)) {
                ok = true;
                hmem = nullptr;  // 系统接管所有权
              }
              CloseClipboard();
            }
          }
          if (hmem) GlobalFree(hmem);
        }
      }
    }
  }
  if (conv) conv->Release();
  if (frame) frame->Release();
  if (decoder) decoder->Release();
  if (factory) factory->Release();
  if (com_owned) CoUninitialize();
  showSidebarToast(
      ok ? std::wstring(tr(L"图片已复制到剪贴板", L"Image copied to clipboard"))
         : std::wstring(tr(L"复制图片失败", L"Failed to copy image")),
      ok ? ToastTone::Success : ToastTone::Warning);
#else
  showSidebarToast(std::wstring(tr(L"当前平台暂不支持复制图片", L"Image copy not supported on this platform")),
                   ToastTone::Warning);
#endif
}

void AppController::saveImageAsDialog(std::wstring_view src_path) {
  if (src_path.empty()) return;
  const std::filesystem::path src(src_path);
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::SaveFile;
  opt.multiple = false;
  opt.title = std::wstring(tr(L"图片另存为", L"Save image as"));
  opt.defaultName = src.filename().empty() ? L"image.png" : src.filename().wstring();
  opt.filters = {{L"Images (*.png;*.jpg;*.webp;*.gif)", L"png;jpg;jpeg;webp;gif"}};
  auto chosen = el::ui::showFileDialog(opt);
  if (chosen.empty() || chosen.front().empty()) return;
  std::error_code ec;
  const bool ok = std::filesystem::copy_file(
      compat::toNativeLongPath(src),
      compat::toNativeLongPath(std::filesystem::path(chosen.front())),
      std::filesystem::copy_options::overwrite_existing, ec);
  showSidebarToast(
      ok ? std::wstring(tr(L"图片已保存", L"Image saved"))
         : std::wstring(tr(L"保存图片失败", L"Failed to save image")),
      ok ? ToastTone::Success : ToastTone::Warning);
}

bool AppController::addPendingClipboardImage(const el::ClipboardImage& img) {
  if (img.empty()) {
    showSidebarToast(std::wstring(tr(L"无法读取剪贴板中的图片", L"Failed to read clipboard image")),
                     ToastTone::Warning);
    return false;
  }
  if (active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable) return false;
#ifdef _WIN32
  std::error_code ec;
  const std::filesystem::path dir = dsh_home_ / "tmp-attachments";
  std::filesystem::create_directories(compat::toNativeLongPath(dir), ec);
  static std::atomic<uint64_t> s_clip_seq{0};
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
  const uint64_t seq = ++s_clip_seq;
  const std::filesystem::path out_path =
      dir / ("clipboard-" + std::to_string(ms) + "-" + std::to_string(seq) + ".png");

  const HRESULT init_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const bool com_owned = SUCCEEDED(init_hr);
  bool ok = false;
  IWICImagingFactory* factory = nullptr;
  IWICStream* stream = nullptr;
  IWICBitmapEncoder* encoder = nullptr;
  IWICBitmapFrameEncode* frame = nullptr;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&factory))) &&
      factory &&
      SUCCEEDED(factory->CreateStream(&stream)) && stream &&
      SUCCEEDED(stream->InitializeFromFilename(out_path.wstring().c_str(), GENERIC_WRITE)) &&
      SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) && encoder &&
      SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
      SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && frame &&
      SUCCEEDED(frame->Initialize(nullptr)) &&
      SUCCEEDED(frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height)))) {
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppRGBA;
    if (SUCCEEDED(frame->SetPixelFormat(&fmt))) {
      std::vector<uint8_t> buf = img.rgba;
      if (IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA)) {
        for (size_t i = 0; i + 3 < buf.size(); i += 4) std::swap(buf[i], buf[i + 2]);
      }
      const UINT stride = static_cast<UINT>(img.width) * 4u;
      if (SUCCEEDED(frame->WritePixels(static_cast<UINT>(img.height), stride,
                                       static_cast<UINT>(buf.size()), buf.data())) &&
          SUCCEEDED(frame->Commit()) &&
          SUCCEEDED(encoder->Commit())) {
        ok = true;
      }
    }
  }
  if (frame) frame->Release();
  if (encoder) encoder->Release();
  if (stream) stream->Release();
  if (factory) factory->Release();
  if (com_owned) CoUninitialize();
  if (!ok) {
    std::filesystem::remove(compat::toNativeLongPath(out_path), ec);
    showSidebarToast(std::wstring(tr(L"粘贴图片编码失败", L"Failed to encode pasted image")),
                     ToastTone::Warning);
    return false;
  }
  addPendingAttachment(out_path.wstring());
  return true;
#else
  (void)img;
  return false;
#endif
}

bool AppController::hasAnyBlockingModalOpen() const noexcept {
  return isModalObscuringWebView() ||
         sidebar_action_modal_.kind != SidebarModalKind::None ||
         pending_feedback_modal_.has_value() ||
         pending_team_disable_session_id_.has_value();
}

bool AppController::handleComposerPasteFiles(const std::vector<std::wstring>& paths) {
  if (paths.empty()) return false;
  // 只读子代理拒绝文件入队，但仍返回 true 消费本次粘贴，防止穿透到下方的位图/纯文本分支
  if (active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable) return true;
  addDroppedFiles(paths);
  return true;
}

bool AppController::pasteClipboardPayloadIfAvailable() {
  if (active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable) return false;
  if (el::platform().hasClipboardFiles()) {
    const auto files = el::platform().clipboardFiles();
    if (!files.empty()) return handleComposerPasteFiles(files);
  }
  if (el::platform().hasClipboardImage()) {
    // 优先使用无锁格式探测避免拷贝大段剪贴板文本
    if (el::platform().hasClipboardText() && el::platform().clipboardHasOfficeRichFormat()) return false;
    return addPendingClipboardImage(el::platform().clipboardImage());
  }
  return false;
}

void sweepStaleClipboardAttachmentsIn(const std::filesystem::path& dsh_home) {
  std::error_code ec;
  const auto dir = dsh_home / "tmp-attachments";
  if (!std::filesystem::is_directory(compat::toNativeLongPath(dir), ec) || ec) return;
  const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
  for (auto it = std::filesystem::directory_iterator(compat::toNativeLongPath(dir), ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    std::error_code e2;
    if (!it->is_regular_file(e2) || e2) continue;
    if (!it->path().filename().wstring().starts_with(L"clipboard-")) continue;
    const auto mtime = it->last_write_time(e2);
    if (!e2 && mtime < cutoff) std::filesystem::remove(it->path(), e2);
  }
}

void AppController::sweepStaleClipboardAttachments() {
  sweepStaleClipboardAttachmentsIn(dsh_home_);
}

}  // namespace dsh::ui
