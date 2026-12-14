#include "ui/views/shell/shell_views.h"

#include "el/widgets/pdf_viewer.h"
#include "el/widgets/spreadsheet.h"
#include "ui/widgets/form_controls.h"

#include <filesystem>

namespace dsh::ui {

namespace {

// Office 文档加载失败提示卡片（本地工作区附带系统应用打开兜底按钮）
void renderOfficeErrorCard(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           std::wstring_view message,
                           const std::wstring& file_path) {
  el::ui::Column(
      el::Mod()
          .fillMaxSize()
          .padding(24.f)
          .gapSize(12.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        el::ui::TextProps ep{message, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        el::ui::Text(ep);
        if (!ctrl->isActiveWorkspaceRemote() && !file_path.empty()) {
          renderSecondaryOutlineBtn(
              pal, ctrl->tr(L"使用系统应用打开", L"Open in system app"), true, false,
              [ctrl, fp = file_path]() {
                std::filesystem::path target(fp);
                if (target.is_relative() && !ctrl->activeWorkspacePath().empty()) {
                  target = std::filesystem::path(ctrl->activeWorkspacePath()) / target;
                }
                ctrl->openExternalPath(target.wstring());
              });
        }
      });
}

}  // namespace

void renderOfficeDocumentPreview(const std::shared_ptr<AppController>& ctrl,
                                 const OpenFileTab& ft,
                                 const DshPalette& pal) {
  if (ft.preview_kind == FilePreviewKind::Pdf || ft.preview_kind == FilePreviewKind::OfficePdf) {
    if (!ft.pdf_doc) {
      const std::wstring msg =
          !ft.office_pdf_error.empty()
              ? ft.office_pdf_error
              : std::wstring(ctrl->tr(L"无法加载 PDF 文档", L"Unable to load PDF document"));
      renderOfficeErrorCard(ctrl, pal, msg, ft.path);
      return;
    }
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
    return;
  }

  if (ft.preview_kind == FilePreviewKind::Spreadsheet) {
    if (!ft.workbook || ft.workbook->empty()) {
      renderOfficeErrorCard(ctrl, pal,
                            ctrl->tr(L"电子表格为空或无法解析", L"Spreadsheet is empty or invalid"),
                            ft.path);
      return;
    }
    el::ui::Key(ft.reload_rev + 0x5EE70000ULL, [&]() {
      el::ui::SpreadsheetViewProps sp;
      sp.workbook = ft.workbook;
      sp.showFormulaBar = true;
      sp.showSheetTabs = true;
      sp.showGridLines = true;
      el::ui::SpreadsheetView(sp, el::Mod().fillMaxSize());
    });
  }
}

}  // namespace dsh::ui
