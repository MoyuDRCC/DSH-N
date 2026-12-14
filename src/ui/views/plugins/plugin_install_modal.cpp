#include "ui/views/plugins/plugin_install_modal.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace dsh::ui {

namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

struct ConnectorMeta {
  std::wstring title;
  std::wstring desc;
  std::wstring pkg_name;
  std::wstring version;
};

// 弹窗关闭淡出动画期间的内容快照，防止退场 140ms 过程中内容闪空塌缩
struct InstallModalSnapshot {
  bool valid = false;
  ConnectorInstallStage stage = ConnectorInstallStage::Idle;
  bool pending = false;
  std::string target_id;
  ConnectorMeta meta;
  std::vector<std::string> lines;
  std::string err_u8;
  bool was_cancelled = false;
  bool details_open = false;
  bool enabling = false;
};

struct UninstallModalSnapshot {
  std::string pid;
  ConnectorMeta meta;
  bool busy = false;
};

// 解析官方连接器展示元数据（优先取静态目录双语字段，并结合运行时清单补齐包名与版本）
ConnectorMeta resolveConnectorMeta(const std::shared_ptr<AppController>& ctrl,
                                   std::string_view target_id) {
  const bool en = ctrl->isEnglish();
  ConnectorMeta meta;
  if (const auto* spec = plugin::findOfficialConnectorById(target_id)) {
    meta.title = utf::utf8ToWide(en ? spec->title_en : spec->title_zh);
    meta.desc = utf::utf8ToWide(en ? spec->desc_en : spec->desc_zh);
    meta.pkg_name = utf::utf8ToWide(spec->package_name);
    meta.version = utf::utf8ToWide(spec->version);
  }
  if (auto info = ctrl->pluginManager().getPluginInfo(target_id)) {
    if (meta.title.empty()) {
      meta.title = utf::utf8ToWide(en ? info->manifest.name_en : info->manifest.name_zh);
    }
    if (meta.desc.empty()) {
      meta.desc = utf::utf8ToWide(en ? info->manifest.desc_en : info->manifest.desc_zh);
    }
    if (meta.pkg_name.empty()) {
      meta.pkg_name = utf::utf8ToWide(info->manifest.package_name);
    }
    if (meta.version.empty()) {
      meta.version = utf::utf8ToWide(info->manifest.version);
    }
  }
  if (meta.title.empty()) meta.title = utf::utf8ToWide(target_id);
  return meta;
}

void renderModalText(std::wstring_view text,
                     float size,
                     float line_h,
                     int weight,
                     el::TokenId color_tok,
                     el::Modifier mod = {},
                     bool mono = false,
                     el::Align align = el::Align::Start,
                     bool single_line = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.lineHeight = line_h;
  f.weight = weight;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f;
  tp.align = align;
  tp.wrap = !single_line;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

// 绘制 28px 实心绿色对勾徽章（对齐原版 IconCheckCircleFillRegular size=28）
void renderSuccessCheckBadge(const DshPalette& pal, float size = 28.f) {
  el::ui::PaintBoxProps pb;
  pb.paint = [pal](el::Canvas& cv, const el::Rect& r) {
    const float d = std::min(r.w, r.h);
    const el::Rect circle{r.x + (r.w - d) * 0.5f, r.y + (r.h - d) * 0.5f, d, d};
    cv.fillEllipse(circle, pal.success);
    const el::Color fg(0xFFFFFFFFu);
    const float stroke = std::max(1.8f, d * 0.085f);
    const el::Point p1{circle.x + d * 0.28f, circle.y + d * 0.52f};
    const el::Point p2{circle.x + d * 0.44f, circle.y + d * 0.67f};
    const el::Point p3{circle.x + d * 0.72f, circle.y + d * 0.36f};
    cv.drawLine(p1, p2, fg, stroke);
    cv.drawLine(p2, p3, fg, stroke);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

enum class WizardBtnStyle : uint8_t {
  Primary,
  Outline,
  DangerPrimary,
};

struct WizardBtnVisual : el::VisualBase {
  el::Color rest_bg{0u};
  el::Color hover_bg{0u};
  el::Color active_bg{0u};
  el::Color border_col{0u};
  float border_w = 0.f;
  float radius = 12.f;
};

void drawWizardBtnSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const WizardBtnVisual*>(vp);
  el::Color fill = v.rest_bg.mix(v.hover_bg, std::clamp(v.hoverT, 0.f, 1.f));
  if (v.activeT > 0.01f && v.active_bg.a() > 0) {
    fill = fill.mix(v.active_bg, std::clamp(v.activeT, 0.f, 1.f));
  }
  if (fill.a() > 0) cv.fillRoundRect(v.bounds, v.radius, fill);
  if (v.border_w > 0.f && v.border_col.a() > 0) {
    cv.strokeRoundRect(v.bounds, v.radius, v.border_col, v.border_w);
  }
}

// 统一渲染向导与卸载弹窗按钮（返回 NodeRef 支持弹窗打开时自动聚焦）
el::NodeRef renderWizardActionBtn(const DshPalette& pal,
                                  std::wstring_view label,
                                  WizardBtnStyle style,
                                  float height,
                                  bool full_width,
                                  bool disabled,
                                  bool loading,
                                  std::function<void()> on_click) {
  auto vis = std::make_shared<WizardBtnVisual>();
  el::TokenId fg_tok = el::Tk::kColorTextPrimary;
  el::Color dot_col = pal.text_secondary;
  int weight = 400;

  if (style == WizardBtnStyle::Primary) {
    vis->rest_bg = pal.btn_primary_fill;
    vis->hover_bg = disabled ? pal.btn_primary_fill : pal.btn_primary_hover;
    vis->active_bg = pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f);
    fg_tok = el::Tk::kColorBgPage;
    dot_col = pal.btn_primary_fg;
    weight = 500;
  } else if (style == WizardBtnStyle::DangerPrimary) {
    vis->rest_bg = pal.danger;
    vis->hover_bg = disabled ? pal.danger : pal.danger.withAlpha(0.88f);
    vis->active_bg = pal.danger.withAlpha(0.78f);
    fg_tok = el::Tk::kColorBgPage;
    dot_col = el::Color(0xFFFFFFFFu);
    weight = 500;
  } else {
    vis->rest_bg = el::Color(0u);
    vis->hover_bg = disabled ? el::Color(0u) : pal.bg_hover;
    vis->active_bg = pal.bg_active;
    vis->border_col = pal.border_card;
    vis->border_w = 0.5f;
  }

  const bool compact = (height <= 32.f);
  vis->radius = compact ? 10.f : 12.f;

  el::Modifier mod = el::Mod()
                         .fixedHeight(height)
                         .padding(compact ? 12.f : 14.f, 0.f)
                         .gapSize(6.f)
                         .radius(vis->radius)
                         .opacity(disabled ? 0.4f : 1.f)
                         .alignItems(el::Align::Center)
                         .justifyContent(el::Justify::Center)
                         .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand);
  if (full_width) mod.fillMaxWidth();

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Button;
  spec.layout = el::LayoutKind::Row;
  spec.visual = std::move(vis);
  spec.draw = &drawWizardBtnSurface;
  spec.interactionPaint =
      disabled ? el::InteractionPaintPolicy::None : el::InteractionPaintPolicy::Animated;
  spec.hitTestable = true;
  spec.focusable = !disabled;
  spec.onEvent = disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click));

  return el::Emit(spec, std::move(mod), [&]() {
    if (loading) {
      renderStateDot(SessionDotState::Ongoing, dot_col, 14.f);
    }
    const float font_sz = compact ? 13.f : 14.f;
    const float line_h = compact ? 20.f : 22.f;
    if (style == WizardBtnStyle::DangerPrimary) {
      el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
      f.size = font_sz;
      f.lineHeight = line_h;
      f.weight = weight;
      el::ui::PaintBoxProps pb;
      const std::wstring lbl_w(label);
      pb.measure = [lbl_w, f](const el::Constraints&) -> el::Size {
        const auto m = el::shaper().measure(lbl_w, f, el::kInfinity, false);
        return {std::ceil(m.width), f.lineHeight};
      };
      pb.paint = [lbl_w, f](el::Canvas& cv, const el::Rect& r) {
        el::paintText(cv, lbl_w, f, r, el::Color(0xFFFFFFFFu), el::Align::Center, false, true);
      };
      el::ui::PaintBox(pb);
    } else {
      renderModalText(label, font_sz, line_h, weight, fg_tok, {}, false, el::Align::Center, true);
    }
  });
}

// 渲染连接器信息卡片（48×48 图标 + 名称 + 简述 + 包名/版本）
void renderConnectorSubjectCard(const std::string& target_id,
                                const ConnectorMeta& meta,
                                const DshPalette& pal) {
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .border(pal.border_card, 0.5f)
          .radius(16.f)
          .padding(16.f)
          .gapSize(14.f)
          .alignItems(el::Align::Center),
      [&]() {
        renderPluginArtworkTile(target_id, target_id, pal, 48.f, 36.f, 16.f);
        el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).wrapItems(true),
                      [&]() {
                        renderModalText(meta.title, 15.f, 22.f, 600, el::Tk::kColorTextPrimary, {}, false,
                                        el::Align::Start, true);
                        if (!meta.version.empty()) {
                          const bool has_v = (meta.version.front() == L'v' || meta.version.front() == L'V');
                          const std::wstring ver_tag = has_v ? meta.version : (L"v" + meta.version);
                          renderPluginStatusTag(ver_tag, PluginTagTone::Neutral, pal);
                        }
                      });
          if (!meta.desc.empty()) {
            renderModalText(meta.desc, 13.f, 19.f, 400, el::Tk::kColorTextSecondary,
                            el::Mod().fillMaxWidth());
          }
          if (!meta.pkg_name.empty()) {
            renderModalText(meta.pkg_name, 12.f, 18.f, 400, el::Tk::kColorTextPlaceholder,
                            el::Mod().fillMaxWidth(), true, el::Align::Start, true);
          }
        });
      });
}

// 渲染可折叠的等宽实时安装日志区（最大高 220px，支持滚轮与边缘渐隐）
void renderInstallLogPanel(const std::shared_ptr<AppController>& ctrl,
                           const std::vector<std::string>& lines,
                           bool settled,
                           const DshPalette& pal) {
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_l1, 0.5f)
          .radius(10.f)
          .padding(12.f, 10.f),
      [&]() {
        if (lines.empty()) {
          renderModalText(
              settled ? ctrl->tr(L"本次安装没有收到终端输出", L"No output from this install reached the details")
                      : ctrl->tr(L"正在等待安装输出…", L"Waiting for installation output…"),
              12.f, 18.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth(), true);
          return;
        }
        std::string joined;
        for (size_t i = 0; i < lines.size(); ++i) {
          if (i > 0) joined.push_back('\n');
          joined += lines[i];
        }
        const std::wstring log_w = utf::utf8ToWide(joined);
        (void)renderBoundedScrollContainer(
            220.f, true, pal.bg_subtle, 14.f, 6.f, 0.f,
            [&]() {
              el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
              mf.size = 11.5f;
              mf.lineHeight = 18.f;
              el::ui::TextProps tp{log_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
              tp.fontSpec = &mf;
              tp.wrap = true;
              tp.selectable = true;
              el::ui::Text(tp, el::Mod().fillMaxWidth());
            });
      });
}

std::wstring_view stageHeadingText(const std::shared_ptr<AppController>& ctrl,
                                   ConnectorInstallStage stage,
                                   bool was_cancelled) noexcept {
  switch (stage) {
    case ConnectorInstallStage::Starting:
      return ctrl->tr(L"正在准备安装…", L"Preparing installation…");
    case ConnectorInstallStage::Running:
      return ctrl->tr(L"插件安装中…", L"Installing the plugin…");
    case ConnectorInstallStage::Applying:
      return ctrl->tr(L"正在应用配置，请稍候…", L"Applying configuration, please wait…");
    case ConnectorInstallStage::Cancelling:
      return ctrl->tr(L"正在停止安装…", L"Stopping installation…");
    case ConnectorInstallStage::Done:
      return ctrl->tr(L"已安装", L"Installed");
    case ConnectorInstallStage::Failed:
      return ctrl->tr(L"插件安装失败", L"The plugin could not be installed");
    case ConnectorInstallStage::Confirmed:
      return was_cancelled ? ctrl->tr(L"已取消安装", L"Installation cancelled")
                           : ctrl->tr(L"安装插件", L"Install plugin");
    case ConnectorInstallStage::Idle:
      break;
  }
  return {};
}

}  // namespace

void renderOfficialConnectorInstallModal(const std::shared_ptr<AppController>& ctrl,
                                         const std::shared_ptr<ConnectorsController>& conn,
                                         const DshPalette& pal) {
  if (!ctrl || !conn) return;

  el::ui::Key(fnv1a64("official_connector_install_modal"), [&]() {
    auto prev_stage = el::ui::UseState<ConnectorInstallStage>(ConnectorInstallStage::Idle);
    auto primary_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto cached = el::ui::UseState<InstallModalSnapshot>(InstallModalSnapshot{});

    const bool open = conn->isInstallWizardOpen();
    const ConnectorInstallStage stage = conn->installStage();
    const bool pending = conn->isInstallPending();
    const std::string target_id = conn->installTargetId();
    const auto& lines = conn->installDetailLines();
    const std::string& err_u8 = conn->installError();
    const bool was_cancelled = conn->installWasCancelled();
    const bool details_open = conn->isInstallDetailsOpen();
    const bool enabling = conn->isInstallEnabling();

    const bool entered_done =
        open && stage == ConnectorInstallStage::Done && prev_stage.peek() != ConnectorInstallStage::Done;
    if (prev_stage.peek() != stage) {
      prev_stage.mutate() = stage;
    }

    if (open) {
      cached.mutate() = InstallModalSnapshot{
          true, stage, pending, target_id, resolveConnectorMeta(ctrl, target_id),
          lines, err_u8, was_cancelled, details_open, enabling};
    }

    const InstallModalSnapshot& snap = cached.peek();
    const bool has_content = open || snap.valid;
    const std::wstring_view heading =
        has_content ? stageHeadingText(ctrl, snap.stage, snap.was_cancelled) : std::wstring_view{};
    const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
    const float max_body_h = std::max(260.f, std::min(win_h * 0.85f, 800.f) - 128.f);

    el::ui::DialogProps dp;
    dp.title = heading;
    dp.width = 560.f;
    dp.maxBodyHeight = max_body_h;
    dp.closeOnEsc = true;
    dp.closeOnClickModal = !pending;
    dp.showClose = true;
    dp.autoFocus = true;
    dp.headerDivider = false;
    dp.onClose = [conn]() { conn->closeInstallWizard(); };
    // 对齐原版 headless wizard 顶部栏：仅保留右上角关闭按钮（安装中点击收起并保持后台任务运行）
    dp.header = [&]() {
      el::ui::Row(
          el::Mod().fillMaxWidth().padding(20.f, 16.f, 16.f, 0.f).alignItems(el::Align::Center),
          [&]() {
            el::ui::Box(el::Mod().growWeight(1.f));
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fixedWidth(28.f)
                    .fixedHeight(28.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                el::ui::makeActivatableHandler([conn, open]() {
                  if (!open) return;
                  conn->closeInstallWizard();
                }),
                [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_tertiary); },
                pal.bg_active, true, false);
          });
    };

    auto renderFooter = [&]() {
      if (!has_content) return;
      if (snap.stage == ConnectorInstallStage::Done) {
        primary_ref.mutate() = renderWizardActionBtn(
            pal,
            snap.enabling ? ctrl->tr(L"正在启用…", L"Enabling…")
                          : ctrl->tr(L"立即启用", L"Enable now"),
            WizardBtnStyle::Primary, 40.f, true, snap.enabling, snap.enabling,
            [conn, open]() {
              if (!open) return;
              conn->enableAfterInstall();
            });
      } else if (snap.stage == ConnectorInstallStage::Failed || snap.stage == ConnectorInstallStage::Confirmed) {
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          (void)renderWizardActionBtn(
              pal, ctrl->tr(L"关闭", L"Close"), WizardBtnStyle::Outline, 36.f, false, false, false,
              [conn, open]() {
                if (!open) return;
                conn->closeInstallWizard();
              });
          primary_ref.mutate() = renderWizardActionBtn(
              pal,
              snap.stage == ConnectorInstallStage::Failed ? ctrl->tr(L"重试", L"Retry")
                                                          : ctrl->tr(L"安装", L"Install"),
              WizardBtnStyle::Primary, 36.f, false, false, false,
              [conn, open]() {
                if (!open) return;
                conn->retryOfficialConnectorInstall();
              });
        });
      }
    };

    const bool has_footer =
        has_content && (snap.stage == ConnectorInstallStage::Done || snap.stage == ConnectorInstallStage::Failed ||
                        snap.stage == ConnectorInstallStage::Confirmed);

    auto renderBody = [&]() {
      if (!has_content) return;
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(16.f), [&]() {
        // 1) 居中英雄状态区（28px 动态状态点 / 绿色对勾 / 警示图标 + 标题 + 副说明）
        el::ui::Column(
            el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 4.f).gapSize(10.f).alignItems(el::Align::Center),
            [&]() {
              el::ui::Box(
                  el::Mod().fixedWidth(44.f).fixedHeight(44.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center),
                  [&]() {
                    if (snap.pending) {
                      renderStateDot(SessionDotState::Ongoing, pal.accent, 28.f);
                    } else if (snap.stage == ConnectorInstallStage::Done) {
                      renderSuccessCheckBadge(pal, 28.f);
                    } else {
                      renderDshIcon(DshIcon::WarningTriangle, 28.f, pal.warning);
                    }
                  });

              renderModalText(heading, 18.f, 26.f, 600, el::Tk::kColorTextPrimary,
                              el::Mod().fillMaxWidth(), false, el::Align::Center);

              if (snap.stage == ConnectorInstallStage::Done) {
                renderModalText(
                    ctrl->tr(L"连接器已准备就绪，立即启用后即可在对话中使用。",
                             L"Ready to use. Enable it now to start using it in conversations."),
                    13.f, 20.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false,
                    el::Align::Center);
              } else if (snap.stage == ConnectorInstallStage::Failed) {
                const std::wstring err_w =
                    !snap.err_u8.empty()
                        ? utf::utf8ToWide(snap.err_u8)
                        : std::wstring(ctrl->tr(L"安装未完成，请展开安装详情查看原因后重试。",
                                                L"Installation failed. Check install details and try again."));
                renderModalText(err_w, 13.f, 20.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth(),
                                false, el::Align::Center);
              } else if (snap.stage == ConnectorInstallStage::Confirmed && snap.was_cancelled) {
                renderModalText(
                    ctrl->tr(L"已取消安装，插件未启用，下载的文件可能保留。",
                             L"Installation cancelled; the plugin is not enabled, and downloaded files may remain."),
                    13.f, 20.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false,
                    el::Align::Center);
              }
            });

        // 2) 连接器信息卡片（48×48 图标 + 名称 + 简述）
        renderConnectorSubjectCard(snap.target_id, snap.meta, pal);

        // 3) 详情折叠开关 + 安装中的取消按钮行
        const bool show_details_toggle =
            snap.pending || snap.stage == ConnectorInstallStage::Failed || !snap.lines.empty();
        if (show_details_toggle || snap.pending) {
          el::ui::Row(
              el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center),
              [&]() {
                if (show_details_toggle) {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .padding(6.f, 4.f)
                          .gapSize(4.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                      el::ui::makeActivatableHandler([conn, open, next = !snap.details_open]() {
                        if (!open) return;
                        conn->setInstallDetailsOpen(next);
                      }),
                      [&]() {
                        renderModalText(
                            snap.details_open ? ctrl->tr(L"收起安装详情", L"Hide install details")
                                              : ctrl->tr(L"查看安装详情", L"Show install details"),
                            13.f, 20.f, 400, el::Tk::kColorTextSecondary, {}, false, el::Align::Start,
                            true);
                        renderAnimatedChevron(snap.details_open, 12.f, pal.text_secondary);
                      },
                      pal.bg_active, true, false);
                }

                el::ui::Box(el::Mod().growWeight(1.f));

                if (snap.pending) {
                  const bool is_cancelling = (snap.stage == ConnectorInstallStage::Cancelling);
                  (void)renderWizardActionBtn(
                      pal,
                      is_cancelling ? ctrl->tr(L"正在停止安装…", L"Stopping installation…")
                                    : ctrl->tr(L"取消安装", L"Cancel install"),
                      WizardBtnStyle::Outline, 32.f, false, is_cancelling, false,
                      [conn, open]() {
                        if (!open) return;
                        conn->cancelOfficialConnectorInstall();
                      });
                }
              });
        }

        // 4) 可折叠实时单等宽日志区
        if (show_details_toggle && snap.details_open) {
          el::ui::Key(fnv1a64("install_log_panel"), [&]() {
            renderInstallLogPanel(ctrl, snap.lines, !snap.pending, pal);
          });
        }
      });
    };

    el::ui::Dialog(dp, std::move(renderBody), open,
                   has_footer ? el::Slot(std::move(renderFooter)) : el::Slot{});

    if (entered_done) {
      el::postDelayed(0.0, [primary_ref]() {
        if (primary_ref.valid() && primary_ref.peek().valid()) {
          el::requestFocus(primary_ref.peek(), false);
        }
      });
    }
  });
}

void renderOfficialConnectorUninstallModal(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    el::State<std::string> confirm_uninstall_id,
    std::function<void(const std::string&)> on_uninstalled) {
  if (!ctrl || !conn) return;

  el::ui::Key(fnv1a64("official_connector_uninstall_modal"), [&]() {
    auto was_open = el::ui::UseState<bool>(false);
    auto confirm_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto cached = el::ui::UseState<UninstallModalSnapshot>(UninstallModalSnapshot{});

    const std::string pid = confirm_uninstall_id.get();
    const bool open = !pid.empty();
    const bool busy = open && conn->isOfficialConnectorBusy(pid);
    const bool just_opened = open && !was_open.peek();
    if (just_opened) {
      was_open.mutate() = true;
    } else if (!open && was_open.peek()) {
      was_open.mutate() = false;
    }

    if (open) {
      cached.mutate() = UninstallModalSnapshot{pid, resolveConnectorMeta(ctrl, pid), busy};
    }

    const UninstallModalSnapshot& snap = cached.peek();
    const bool has_snap = open || !snap.pid.empty();
    const bool btn_busy = open ? busy : snap.busy;
    const std::wstring dlg_title =
        has_snap ? (ctrl->isEnglish() ? (L"Uninstall \"" + snap.meta.title + L"\"?")
                                      : (L"卸载「" + snap.meta.title + L"」？"))
                 : std::wstring{};

    el::ui::DialogProps dp;
    dp.title = dlg_title;
    dp.width = 430.f;
    dp.titleWeight = 500;
    dp.closeOnEsc = true;
    dp.closeOnClickModal = !busy;
    dp.showClose = !busy;
    dp.autoFocus = true;
    dp.beforeClose = [busy]() { return !busy; };
    dp.onClose = [confirm_uninstall_id]() mutable { confirm_uninstall_id.set(std::string{}); };

    el::ui::Dialog(
        dp,
        [&]() {
          if (!has_snap) return;
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            renderModalText(
                ctrl->tr(L"卸载后它提供的功能会消失。",
                         L"What it provides goes away once it is uninstalled."),
                14.f, 22.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
            renderModalText(
                ctrl->tr(L"卸载仅移除 DSH 本地缓存的可执行文件与技能，你在飞书、企业微信、钉钉、腾讯会议或第三方服务的登录状态与授权将被保留。",
                         L"Uninstalling only removes binaries and skills cached locally by DSH. Your sign-in state and authorizations for Feishu, WeCom, DingTalk, Tencent Meeting, or third-party services are preserved."),
                13.f, 20.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
          });
        },
        open,
        [&]() {
          if (!has_snap) return;
          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            (void)renderWizardActionBtn(
                pal, ctrl->tr(L"取消", L"Cancel"), WizardBtnStyle::Outline, 36.f, false, btn_busy, false,
                [confirm_uninstall_id, open]() mutable {
                  if (!open) return;
                  confirm_uninstall_id.set(std::string{});
                });

            confirm_ref.mutate() = renderWizardActionBtn(
                pal,
                btn_busy ? ctrl->tr(L"正在卸载…", L"Uninstalling…")
                         : ctrl->tr(L"卸载", L"Uninstall"),
                WizardBtnStyle::DangerPrimary, 36.f, false, btn_busy, btn_busy,
                [conn, confirm_uninstall_id, on_uninstalled, pid, open]() mutable {
                  if (!open) return;
                  conn->uninstallOfficialConnectorAsync(
                      pid, [confirm_uninstall_id, on_uninstalled, pid](bool ok) mutable {
                        if (confirm_uninstall_id.valid() && confirm_uninstall_id.peek() == pid) {
                          confirm_uninstall_id.set(std::string{});
                        }
                        if (ok && on_uninstalled) on_uninstalled(pid);
                      });
                });
          });
        });

    if (just_opened) {
      el::postDelayed(0.0, [confirm_ref]() {
        if (confirm_ref.valid() && confirm_ref.peek().valid()) {
          el::requestFocus(confirm_ref.peek(), false);
        }
      });
    }
  });
}

}  // namespace dsh::ui
