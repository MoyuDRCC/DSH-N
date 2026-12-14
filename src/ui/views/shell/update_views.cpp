#include "ui/views/shell/update_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <string>

namespace dsh::ui {

namespace {

std::wstring replacePlaceholder(std::wstring_view tmpl, std::wstring_view key, std::wstring_view val) {
  std::wstring out(tmpl);
  size_t pos = 0;
  while ((pos = out.find(key, pos)) != std::wstring::npos) {
    out.replace(pos, key.size(), val);
    pos += val.size();
  }
  return out;
}

std::wstring localizedFailureSummary(const std::shared_ptr<AppController>& ctrl,
                                     update::UpdateFailureKind kind) {
  using K = update::UpdateFailureKind;
  switch (kind) {
    case K::Configuration:
      return std::wstring(ctrl->tr(
          L"未能应用更新配置。请点击桌面更新入口查看原因。",
          L"Could not apply update settings. Open the desktop update indicator for details."));
    case K::Check:
      return std::wstring(ctrl->tr(
          L"检查更新失败，请稍后重试。",
          L"Could not check for updates. Please try again later."));
    case K::CheckNetwork:
      return std::wstring(ctrl->tr(
          L"检查更新失败，请检查网络连接后重试。",
          L"Could not check for updates. Check your connection and try again."));
    case K::Download:
      return std::wstring(ctrl->tr(
          L"下载更新失败，请重试。",
          L"Could not download the update. Please try again."));
    case K::DownloadSpace:
      return std::wstring(ctrl->tr(
          L"磁盘空间不足，无法下载更新。请释放空间后重试。",
          L"Not enough disk space to download the update. Free up space, then retry."));
    case K::DownloadPermission:
      return std::wstring(ctrl->tr(
          L"无法写入更新文件，请检查目录权限后重试。",
          L"Cannot write the update files. Check the folder permissions and retry."));
    case K::DownloadBusy:
      return std::wstring(ctrl->tr(
          L"更新文件正被占用，请关闭占用它的程序后重试。",
          L"An update file is in use. Close the program using it, then retry."));
    case K::DownloadNetwork:
      return std::wstring(ctrl->tr(
          L"下载更新失败，请检查网络连接后重试。",
          L"Could not download the update. Check your connection and try again."));
    case K::InstallNetwork:
      return std::wstring(ctrl->tr(
          L"安装更新失败，请检查网络连接后重试。",
          L"Could not install the update. Check your connection and try again."));
    case K::StopFailed:
      return std::wstring(ctrl->tr(
          L"未能安全停止任务，更新尚未安装，请稍后重试。",
          L"Could not safely stop the tasks. The update has not been installed. Please try again later."));
    case K::TasksChanged:
      return std::wstring(ctrl->tr(
          L"有新任务开始运行，请重新确认是否停止任务并更新。",
          L"New tasks have started. Confirm again to stop the tasks and update."));
    case K::TasksUnavailable:
      return std::wstring(ctrl->tr(
          L"无法确认任务状态，请在工作区就绪后重试更新。",
          L"Task status is unavailable. Try updating again when the workspace is ready."));
    case K::Install:
    case K::None:
    default:
      return std::wstring(ctrl->tr(
          L"安装更新失败，请稍后重试。",
          L"Could not install the update. Please try again later."));
  }
}

std::wstring localizedConfigErrorDetail(const std::shared_ptr<AppController>& ctrl,
                                        std::string_view code) {
  if (code == "read") {
    return std::wstring(ctrl->tr(L"更新已暂停：无法读取配置文件",
                                 L"Updates paused: cannot read settings file"));
  }
  if (code == "format") {
    return std::wstring(ctrl->tr(L"更新已暂停：配置文件格式有误",
                                 L"Updates paused: invalid settings file"));
  }
  if (code == "channel") {
    return std::wstring(ctrl->tr(L"更新已暂停：channel 只能是 stable、develop 或 nightly",
                                 L"Updates paused: channel must be stable, develop or nightly"));
  }
  if (code == "cleanup") {
    return std::wstring(ctrl->tr(L"更新已暂停：无法清理旧更新，请重启应用",
                                 L"Updates paused: cannot discard previous update; restart the app"));
  }
  return std::wstring(ctrl->tr(L"配置文件异常，更新已暂停",
                               L"Settings file error; updates are paused"));
}

struct UpdatePillCopy {
  std::wstring label;
  std::wstring detail;
};

UpdatePillCopy computeUpdatePillCopy(const std::shared_ptr<AppController>& ctrl,
                                     const update::UpdateSnapshot& snap) {
  if (!snap.config_error.empty()) {
    return {
        std::wstring(ctrl->tr(L"配置不可用", L"Configuration unavailable")),
        localizedConfigErrorDetail(ctrl, snap.config_error),
    };
  }
  const std::wstring ver_w = utf::utf8ToWide(snap.version);
  using P = update::UpdatePhase;
  switch (snap.phase) {
    case P::Checking: {
      std::wstring lbl(ctrl->tr(L"正在检查更新…", L"Checking for updates…"));
      return {lbl, ver_w.empty() ? lbl : ver_w};
    }
    case P::Available: {
      std::wstring lbl(ctrl->tr(L"新版本", L"Update"));
      std::wstring det = ver_w.empty()
                             ? lbl
                             : replacePlaceholder(
                                   replacePlaceholder(ctrl->tr(L"{label}：{version}", L"{label}: {version}"),
                                                      L"{label}", lbl),
                                   L"{version}", ver_w);
      return {std::move(lbl), std::move(det)};
    }
    case P::Downloading: {
      const std::wstring pct_w = std::to_wstring(snap.percent);
      std::wstring lbl = pct_w + L"%";
      std::wstring det = ver_w.empty()
                             ? replacePlaceholder(ctrl->tr(L"正在下载 {percent}%…", L"Downloading {percent}%…"),
                                                  L"{percent}", pct_w)
                             : replacePlaceholder(
                                   replacePlaceholder(
                                       ctrl->tr(L"正在下载更新：{percent}%\n目标版本：{version}",
                                                L"Downloading update: {percent}%\nTarget version: {version}"),
                                       L"{percent}", pct_w),
                                   L"{version}", ver_w);
      return {std::move(lbl), std::move(det)};
    }
    case P::Verifying: {
      std::wstring lbl(ctrl->tr(L"正在校验更新文件…", L"Verifying update files…"));
      return {lbl, ver_w.empty() ? lbl : ver_w};
    }
    case P::Installing: {
      std::wstring lbl(ctrl->tr(L"正在准备重启…", L"Preparing to restart…"));
      return {lbl, ver_w.empty() ? lbl : ver_w};
    }
    case P::Ready: {
      std::wstring lbl(ctrl->tr(L"安装并重启", L"Install and Restart"));
      std::wstring det = ver_w.empty()
                             ? lbl
                             : replacePlaceholder(
                                   replacePlaceholder(ctrl->tr(L"{label}：{version}", L"{label}: {version}"),
                                                      L"{label}", lbl),
                                   L"{version}", ver_w);
      return {std::move(lbl), std::move(det)};
    }
    case P::Error:
      return {
          std::wstring(ctrl->tr(L"重试更新", L"Retry update")),
          localizedFailureSummary(ctrl, snap.failure_kind),
      };
    case P::Idle:
    default:
      return {};
  }
}

bool isBusyPhase(update::UpdatePhase phase) noexcept {
  return phase == update::UpdatePhase::Checking ||
         phase == update::UpdatePhase::Downloading ||
         phase == update::UpdatePhase::Verifying ||
         phase == update::UpdatePhase::Installing;
}

}  // namespace

bool hasDesktopUpdateBadge(const std::shared_ptr<AppController>& ctrl) noexcept {
  if (!ctrl) return false;
  const auto& snap = ctrl->updateSnapshot();
  return snap.phase != update::UpdatePhase::Idle || !snap.config_error.empty();
}

std::wstring formatDesktopUpdateDetail(const std::shared_ptr<AppController>& ctrl) {
  if (!ctrl) return {};
  return computeUpdatePillCopy(ctrl, ctrl->updateSnapshot()).detail;
}

void renderDesktopUpdateIndicator(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  if (!hasDesktopUpdateBadge(ctrl)) return;
  const auto& snap = ctrl->updateSnapshot();
  const UpdatePillCopy copy = computeUpdatePillCopy(ctrl, snap);
  if (copy.label.empty()) return;

  const bool is_error = !snap.config_error.empty() || snap.phase == update::UpdatePhase::Error;
  const bool busy = snap.config_error.empty() && isBusyPhase(snap.phase);
  // 对齐原版 DesktopUpdateIndicator.tsx:76：下载中允许点击打开说明弹窗，检查/校验/准备重启态不可点击
  const bool disabled = busy && snap.phase != update::UpdatePhase::Downloading;

  const el::Color pill_bg = pal.accent.withAlpha(0.08f);
  const el::Color pill_hover = disabled ? pill_bg : pal.accent.withAlpha(0.14f);
  const el::Color pill_border = pal.accent.withAlpha(0.20f);

  el::ui::Key(0x55504450494C4CULL, [&]() {
    renderDshTooltip(
        copy.detail,
        el::Placement::AboveCenter,
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fixedHeight(28.f)
                  .padding(8.f, 0.f)
                  .gapSize(4.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
              pill_bg, pill_hover, 8.f, pill_border, 1.f,
              [ctrl, disabled](el::Event& ev) {
                if (!disabled && ev.type == el::EventType::PointerDown && ev.button == 0) {
                  ctrl->openUpdatePrompt(false);
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                // 左侧 14×14 状态图标槽
                el::ui::Box(
                    el::Mod().fixedWidth(14.f).fixedHeight(14.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                    [&]() {
                      if (is_error) {
                        el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(pal.accent));
                      } else if (busy) {
                        renderStateDot(SessionDotState::Ongoing, pal.accent, 14.f);
                      } else {
                        renderDshIcon(DshIcon::DownloadTray, 14.f, pal.accent);
                      }
                    });

                el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                pf.size = 12.f;
                pf.weight = 500;
                pf.lineHeight = 18.f;
                el::ui::TextProps tp{copy.label, el::Tk::kFontBase, el::Tk::kColorPrimary};
                tp.fontSpec = &pf;
                tp.wrap = false;
                tp.maxLines = 1;
                el::Modifier tmod;
                if (!is_error && snap.phase == update::UpdatePhase::Downloading) {
                  pf.tabularNums = true;
                  tp.align = el::Align::End;
                  tmod.minSize(34.f, 0.f);
                }
                el::ui::Text(tp, std::move(tmod));
              });
        },
        {}, 350);
  });
}

void renderUpdateModals(const std::shared_ptr<AppController>& ctrl) {
  const auto& dlg = ctrl->updateDialog();
  const bool open = (dlg.kind != AppController::UpdateDialogState::Kind::None);
  auto last_dlg = el::ui::UseState(AppController::UpdateDialogState{});
  if (open) {
    last_dlg.mutate() = dlg;
  }
  const auto& view = open ? dlg : last_dlg.peek();
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  const std::wstring ver_w = utf::utf8ToWide(view.version);
  const std::wstring cur_ver_w = utf::utf8ToWide(DSH_APP_VERSION);

  using K = AppController::UpdateDialogState::Kind;
  std::wstring title;
  std::wstring message;
  std::wstring detail;
  switch (view.kind) {
    case K::Checking:
      title = std::wstring(ctrl->tr(L"检查更新", L"Check for Updates"));
      message = std::wstring(ctrl->tr(L"正在检查更新…", L"Checking for updates…"));
      break;
    case K::UpToDate:
      title = std::wstring(ctrl->tr(L"检查更新", L"Check for Updates"));
      message = std::wstring(ctrl->tr(L"已是最新版本", L"You’re up to date!"));
      detail = replacePlaceholder(ctrl->tr(L"当前版本：{version}", L"Current version: {version}"),
                                  L"{version}", cur_ver_w);
      break;
    case K::Available:
      title = std::wstring(ctrl->tr(L"检查更新", L"Check for Updates"));
      message = replacePlaceholder(ctrl->tr(L"发现新版本 {version}", L"New version available: {version}"),
                                   L"{version}", ver_w);
      detail = std::wstring(ctrl->tr(L"下载完成后，可安装并重启应用。",
                                     L"Once the download is complete, you can install the update and restart the app."));
      break;
    case K::DownloadingInfo: {
      const bool verifying = (ctrl->updateSnapshot().phase == update::UpdatePhase::Verifying);
      title = std::wstring(ctrl->tr(L"检查更新", L"Check for Updates"));
      message = verifying ? std::wstring(ctrl->tr(L"正在校验更新文件…", L"Verifying update files…"))
                          : std::wstring(ctrl->tr(L"正在下载更新", L"Downloading update"));
      if (!verifying) {
        detail = std::wstring(ctrl->tr(L"更新正在后台下载，你可以继续使用应用。",
                                       L"The update is downloading in the background. You can continue using the app."));
      }
      break;
    }
    case K::ReadyConfirm:
      title = std::wstring(ctrl->tr(L"DeepSeek Harness 更新", L"DeepSeek Harness Update"));
      message = replacePlaceholder(
          ctrl->tr(L"新版本 {version} 已准备就绪", L"Version {version} is ready to install"),
          L"{version}", ver_w);
#if defined(_WIN32)
      detail = std::wstring(ctrl->tr(
          L"更新期间应用将暂时关闭，完成后会自动打开。\n\n更新可能需要一些时间，请耐心等待，期间请勿重复启动应用。",
          L"The app will close temporarily during the update and reopen automatically when it is complete.\n\nThe update may take some time. Please wait and do not launch the app again during installation."));
#else
      detail = std::wstring(ctrl->tr(
          L"更新期间应用将暂时关闭，完成后会自动打开。",
          L"The app will close during the update and reopen automatically when it is complete."));
#endif
      break;
    case K::ActiveTasksConfirm:
      title = std::wstring(ctrl->tr(L"DeepSeek Harness 更新", L"DeepSeek Harness Update"));
      message = std::wstring(ctrl->tr(L"仍有进行中的任务", L"Tasks are still in progress"));
      detail = std::wstring(ctrl->tr(
          L"更新将停止进行中的任务并重启应用，是否继续？",
          L"Updating will stop the tasks in progress and restart the app. Continue?"));
      break;
    case K::Failure:
      title = std::wstring(ctrl->tr(L"更新失败", L"Update Failed"));
      message = localizedFailureSummary(ctrl, view.failure_kind);
      break;
    case K::ConfigError:
      title = std::wstring(ctrl->tr(L"更新失败", L"Update Failed"));
      message = localizedConfigErrorDetail(ctrl, view.config_error);
      detail = std::wstring(ctrl->tr(
          L"更新配置无法应用。请修正配置文件并重启，或在设置中选择更新渠道。",
          L"Update settings could not be applied. Fix the configuration file and restart, or select an update channel in Settings."));
      break;
    case K::None:
    default:
      break;
  }

  el::ui::DialogProps dp;
  dp.title = title;
  dp.width = 440.f;
  dp.titleWeight = 600;
  dp.closeOnEsc = true;
  dp.closeOnClickModal = (view.kind != K::ActiveTasksConfirm);
  dp.showClose = true;
  dp.onClose = [ctrl]() { ctrl->dismissUpdateDialog(); };

  el::ui::Dialog(
      dp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            if (view.kind == K::Checking) {
              renderStateDot(SessionDotState::Ongoing, pal.accent, 16.f);
            } else if (view.kind == K::ActiveTasksConfirm || view.kind == K::ConfigError) {
              renderDshIcon(DshIcon::WarningTriangle, 16.f, pal.warning);
            } else if (view.kind == K::Failure) {
              renderDshIcon(DshIcon::WarningTriangle, 16.f, pal.danger);
            }
            el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
            mf.size = 14.f;
            mf.weight = 500;
            mf.lineHeight = 22.f;
            el::ui::TextProps mp{message, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            mp.fontSpec = &mf;
            el::ui::Text(mp, el::Mod().growWeight(1.f));
          });

          if (!detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 13.f;
            df.lineHeight = 20.f;
            el::ui::TextProps dp_txt{detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp_txt.fontSpec = &df;
            el::ui::Text(dp_txt, el::Mod().fillMaxWidth());
          }

          if (view.kind == K::ConfigError && !view.config_file_path.empty()) {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_hairline, 0.5f)
                    .radius(8.f)
                    .padding(10.f, 7.f),
                [&]() {
                  el::FontSpec pf = el::Tok::font(el::Tk::kFontMono);
                  pf.size = 11.5f;
                  pf.lineHeight = 17.f;
                  const std::wstring path_w = utf::utf8ToWide(view.config_file_path);
                  el::ui::TextProps pp_txt{path_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                  pp_txt.fontSpec = &pf;
                  pp_txt.selectable = true;
                  el::ui::Text(pp_txt, el::Mod().fillMaxWidth());
                });
          }

          if (!view.technical_details.empty() && (view.kind == K::Failure || view.kind == K::ConfigError)) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().gapSize(6.f).padding(4.f, 4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  [ctrl](el::Event& ev) {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      ctrl->toggleUpdateDialogDetails();
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    renderSpringChevron(view.details_expanded, 12.f, pal.text_tertiary, true);
                    el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                    lf.size = 12.f;
                    el::ui::TextProps lp{ctrl->tr(L"查看技术详情", L"View technical details"),
                                         el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                    lp.fontSpec = &lf;
                    el::ui::Text(lp);
                  });

              renderAnimatedDisclosure(view.details_expanded, [&]() {
                el::ui::Box(
                    el::Mod()
                        .fillMaxWidth()
                        .background(pal.bg_subtle)
                        .border(pal.border_hairline, 0.5f)
                        .radius(8.f)
                        .padding(10.f, 8.f),
                    [&]() {
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
                      tf.size = 11.5f;
                      tf.lineHeight = 17.f;
                      const std::wstring tech_w = utf::utf8ToWide(view.technical_details);
                      el::ui::TextProps tp{tech_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                      tp.fontSpec = &tf;
                      tp.selectable = true;
                      el::ui::Text(tp, el::Mod().fillMaxWidth());
                    });
              });
            });
          }
        });
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          switch (view.kind) {
            case K::Checking: {
              el::ui::ButtonProps later;
              later.label = ctrl->tr(L"稍后", L"Later");
              later.onClick = [ctrl]() { ctrl->dismissUpdateDialog(); };
              el::ui::Button(later);
              break;
            }
            case K::UpToDate:
            case K::Failure: {
              el::ui::ButtonProps ok;
              ok.label = ctrl->tr(L"确定", L"OK");
              ok.type = el::ui::ButtonType::Primary;
              ok.onClick = [ctrl]() { ctrl->dismissUpdateDialog(); };
              el::ui::Button(ok);
              break;
            }
            case K::DownloadingInfo: {
              el::ui::ButtonProps cls;
              cls.label = ctrl->tr(L"关闭", L"Close");
              cls.type = el::ui::ButtonType::Primary;
              cls.onClick = [ctrl]() { ctrl->dismissUpdateDialog(); };
              el::ui::Button(cls);
              break;
            }
            case K::Available: {
              el::ui::ButtonProps dl;
              dl.label = ctrl->tr(L"下载更新", L"Download update");
              dl.type = el::ui::ButtonType::Primary;
              dl.onClick = [ctrl]() { ctrl->startUpdateDownload(); };
              el::ui::Button(dl);
              break;
            }
            case K::ReadyConfirm: {
              el::ui::ButtonProps later;
              later.label = ctrl->tr(L"稍后更新", L"Update later");
              later.onClick = [ctrl]() { ctrl->dismissUpdateDialog(); };
              el::ui::Button(later);

              el::ui::ButtonProps inst;
              inst.label = ctrl->tr(L"安装并重启", L"Install and Restart");
              inst.type = el::ui::ButtonType::Primary;
              inst.onClick = [ctrl]() { ctrl->confirmInstallAndRestart(); };
              el::ui::Button(inst);
              break;
            }
            case K::ActiveTasksConfirm: {
              el::ui::ButtonProps later;
              later.label = ctrl->tr(L"稍后更新", L"Update later");
              later.onClick = [ctrl]() { ctrl->dismissUpdateDialog(); };
              el::ui::Button(later);

              el::ui::ButtonProps stop_upd;
              stop_upd.label = ctrl->tr(L"停止任务并更新", L"Stop tasks and update");
              stop_upd.type = el::ui::ButtonType::Primary;
              stop_upd.onClick = [ctrl]() { ctrl->confirmInstallAndRestart(); };
              el::ui::Button(stop_upd);
              break;
            }
            case K::ConfigError: {
              el::ui::ButtonProps close_btn;
              close_btn.label = ctrl->tr(L"关闭", L"Close");
              close_btn.onClick = [ctrl]() { ctrl->dismissUpdateDialog(); };
              el::ui::Button(close_btn);

              el::ui::ButtonProps show_file;
              show_file.label = ctrl->tr(L"显示配置文件", L"Show settings file");
              show_file.onClick = [ctrl]() { ctrl->revealUpdateConfigFile(); };
              el::ui::Button(show_file);

              el::ui::ButtonProps reload;
              reload.label = view.reloading ? ctrl->tr(L"正在读取…", L"Reloading…")
                                            : ctrl->tr(L"重新读取配置", L"Reload settings");
              reload.type = el::ui::ButtonType::Primary;
              reload.disabled = view.reloading;
              reload.onClick = [ctrl]() { ctrl->reloadUpdateSettingsFromDisk(); };
              el::ui::Button(reload);
              break;
            }
            case K::None:
            default:
              break;
          }
        });
      });
}

}  // namespace dsh::ui
