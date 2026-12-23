#include "ui/views/shell/shell_views.h"

#include "el/core/locale.h"
#include "el/widgets/docx_viewer.h"
#include "el/widgets/pdf_viewer.h"
#include "el/widgets/pptx_viewer.h"
#include "el/widgets/spreadsheet.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/open_in_app.h"

#include <filesystem>

namespace dsh::ui {

namespace {

// 将后端结构化 Office 转换错误码本地化为中英文提示文案
std::wstring localizeOfficeError(const AppController& ctrl, std::wstring_view raw) {
  if (raw == L"office:timeout") {
    return std::wstring(ctrl.tr(L"Office 文档转 PDF 超时，请使用系统应用打开。",
                                L"Converting Office document to PDF timed out. Please open it in an external app."));
  }
  if (raw == L"office:no_soffice") {
    return std::wstring(ctrl.tr(L"未检测到 LibreOffice (soffice)，无法转换预览该 Office 文档。",
                                L"LibreOffice (soffice) was not found to convert this Office document."));
  }
  if (raw == L"office:spawn_failed") {
    return std::wstring(ctrl.tr(L"启动 Office 转换进程失败。", L"Failed to launch the Office conversion process."));
  }
  if (raw == L"office:convert_failed" || raw.empty()) {
    return std::wstring(ctrl.tr(L"Office 文档转 PDF 预览失败，请使用系统应用打开。",
                                L"Failed to convert this Office document to PDF preview."));
  }
  return std::wstring(raw);
}

// 对齐原版 OfficeBody.tsx：居中 36px 文件图标 + 错误提示 + 重试胶囊按钮
void renderOfficeErrorCard(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           std::wstring_view message,
                           const std::wstring& file_path,
                           const std::wstring& content_id) {
  el::ui::Column(
      el::Mod()
          .fillMaxSize()
          .padding(24.f, 0.f)
          .gapSize(16.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        renderFileTypeBadge(file_path, 36.f, /*muted=*/false);
        el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
        fs.size = 13.f;
        fs.weight = 400;
        el::ui::TextProps ep{message, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        ep.fontSpec = &fs;
        ep.wrap = true;
        ep.align = el::Align::Center;
        el::ui::Text(ep, el::Mod().maxSize(420.f, 120.f));

        renderDockRetryCapsuleBtn(pal, ctrl->tr(L"重试", L"Retry"),
                                  [ctrl, content_id]() { ctrl->reloadOpenFileInDock(content_id); });
      });
}

// 缓存中英文 Office 组件本地化表（静态一次性初始化，避免每帧构造数十个 std::wstring）
const el::ui::Locale& makeOfficeLocale(bool english) {
  static const el::ui::Locale kZh = [] {
    el::ui::Locale loc;
    loc.sheetDimStats = L"{0} 行 × {1} 列";
    return loc;
  }();
  static const el::ui::Locale kEn = [] {
    el::ui::Locale loc;
    loc.noData = L"No data";
    loc.prevPage = L"Prev";
    loc.nextPage = L"Next";
    loc.pageInfo = L"{0} / {1}";
    loc.sheetDimStats = L"{0} rows × {1} cols";
    loc.docOutline = L"Outline";
    loc.docOutlineTitle = L"Outline";
    loc.docDefaultTitle = L"Word Document";
    loc.docStats = L"{0} paras · {1} pages";
    loc.slideEmpty = L"No slides available";
    loc.slideThumbnails = L"Slides";
    loc.slideNotes = L"Notes";
    loc.slideHideNotes = L"Hide Notes";
    loc.slideNotesTitle = L"Speaker Notes";
    loc.slideFitZoom = L"Fit {0}%";
    loc.slideImagePlaceholder = L"Image";
    loc.slideObjectPlaceholder = L"Object";
    return loc;
  }();
  return english ? kEn : kZh;
}

}  // namespace

void renderOfficeDocumentPreview(const std::shared_ptr<AppController>& ctrl,
                                 const OpenFileTab& ft,
                                 const std::wstring& content_id,
                                 const DshPalette& pal) {
  // Office 文档预览（PDF / 电子表格 / 原生文档及其动作）插件槽位
  auto renderOfficeSeat = [&]() {
    ctrl->uiPluginHost().renderSeat(pal, "sidebar.right.tab.document.office.pdf,sidebar.right.tab.document.office.spreadsheet,sidebar.right.tab.document.office.native,sidebar.right.tab.document.office.native.action", 36.f);
  };
  if (ft.preview_kind == FilePreviewKind::Pdf || ft.preview_kind == FilePreviewKind::OfficePdf) {
    if (!ft.pdf_doc) {
      const std::wstring msg =
          (ft.preview_kind == FilePreviewKind::OfficePdf)
              ? localizeOfficeError(*ctrl, ft.office_pdf_error)
              : std::wstring(ctrl->tr(L"无法加载 PDF 文档", L"Unable to load PDF document"));
      renderOfficeErrorCard(ctrl, pal, msg, ft.path, content_id);
      return;
    }
    el::ui::Column(el::Mod().fillMaxSize(), [&]() {
      renderOfficeSeat();
      el::ui::Key(ft.reload_rev + 0x70DF0000ULL, [&]() {
      el::ui::PdfViewerProps pp;
      pp.document = ft.pdf_doc;
      pp.fitWidth = true;
      pp.showToolbar = false;
      pp.floatingZoomControls = true;
      pp.englishLabels = ctrl->isEnglish();
      pp.maxCachedPages = 6;
      el::ui::PdfViewer(pp, el::Mod().fillMaxSize());
      });
    });
    return;
  }

  if (ft.preview_kind == FilePreviewKind::WordDoc) {
    // 区分解析失败（!word_doc 渲染错误卡）与合法空文档（word_doc->empty() 交由 DocumentView 内置空态渲染）
    if (!ft.word_doc) {
      const std::wstring base = std::wstring(
          ctrl->tr(L"无法解析该 Word (.docx) 文档，请使用系统应用打开。",
                   L"Unable to preview this Word (.docx) document. Please open it in an external app."));
      const std::wstring msg = ft.office_pdf_error.empty() ? base : (base + L"\n" + ft.office_pdf_error);
      renderOfficeErrorCard(ctrl, pal, msg, ft.path, content_id);
      return;
    }
    el::ui::Column(el::Mod().fillMaxSize(), [&]() {
      renderOfficeSeat();
      el::ui::Key(ft.reload_rev + 0xD0C00000ULL, [&]() {
      el::ui::Provide(makeOfficeLocale(ctrl->isEnglish()), [&]() {
        el::ui::DocumentViewProps dp;
        dp.document = ft.word_doc;
        dp.paperWhite = !ctrl->isDarkTheme();
        dp.showToolbar = true;
        dp.showOutline = false;
        dp.allowZoom = true;
        el::ui::DocumentView(dp, el::Mod().fillMaxSize().border(el::Color(0), 0.f).radius(0.f));
      });
      });
    });
    return;
  }

  if (ft.preview_kind == FilePreviewKind::Presentation) {
    if (!ft.ppt_doc) {
      const std::wstring base = std::wstring(
          ctrl->tr(L"无法解析该 PowerPoint (.pptx) 演示文稿，请使用系统应用打开。",
                   L"Unable to preview this PowerPoint (.pptx) presentation. Please open it in an external app."));
      const std::wstring msg = ft.office_pdf_error.empty() ? base : (base + L"\n" + ft.office_pdf_error);
      renderOfficeErrorCard(ctrl, pal, msg, ft.path, content_id);
      return;
    }
    el::ui::Column(el::Mod().fillMaxSize(), [&]() {
      renderOfficeSeat();
      el::ui::Key(ft.reload_rev + 0x511D0000ULL, [&]() {
      el::ui::Provide(makeOfficeLocale(ctrl->isEnglish()), [&]() {
        el::ui::SlideDeckViewProps pp;
        pp.presentation = ft.ppt_doc;
        pp.showThumbnails = true;
        pp.showNotes = true;
        pp.showControls = true;
        pp.allowZoom = true;
        el::ui::SlideDeckView(pp, el::Mod().fillMaxSize().border(el::Color(0), 0.f).radius(0.f));
      });
      });
    });
    return;
  }

  if (ft.preview_kind == FilePreviewKind::Spreadsheet) {
    if (!ft.workbook || ft.workbook->empty()) {
      renderOfficeErrorCard(ctrl, pal,
                            ctrl->tr(L"电子表格为空或无法解析", L"Spreadsheet is empty or invalid"),
                            ft.path, content_id);
      return;
    }
    el::ui::Column(el::Mod().fillMaxSize(), [&]() {
      renderOfficeSeat();
      el::ui::Key(ft.reload_rev + 0x5EE70000ULL, [&]() {
      el::ui::Provide(makeOfficeLocale(ctrl->isEnglish()), [&]() {
        el::ui::SpreadsheetViewProps sp;
        sp.workbook = ft.workbook;
        sp.showFormulaBar = true;
        sp.showSheetTabs = true;
        sp.showGridLines = true;
        sp.allowZoom = true;
        sp.allowResizeHeaders = true;
        sp.surfaceMode = el::ui::SpreadsheetSurfaceMode::Auto;
        el::ui::SpreadsheetView(sp, el::Mod().fillMaxSize());
      });
      });
    });
  }
}

}  // namespace dsh::ui
