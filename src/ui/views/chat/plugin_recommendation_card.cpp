#include "ui/views/chat/plugin_recommendation_card.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "llm/types.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "plugin/plugin_manager.h"
#include "ui/theme/i18n_catalog.h"
#include "ui/widgets/view_common.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

void renderCardText(std::wstring_view text,
                    float size,
                    float line_h,
                    int weight,
                    el::TokenId color_tok,
                    el::Modifier mod = {},
                    bool single_line = false,
                    bool mono = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.lineHeight = line_h;
  f.weight = weight;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f;
  tp.wrap = !single_line;
  if (single_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void renderThinHairline(el::Color col) {
  el::ui::PaintBoxProps sep;
  sep.paint = [col](el::Canvas& cv, const el::Rect& r) { cv.fillRect({r.x, r.y, r.w, 0.5f}, col); };
  el::ui::PaintBox(sep, el::Mod().fillMaxWidth().fixedHeight(1.f));
}

void renderCardNoticeBlock(std::wstring_view text, float top_pad, const DshPalette& pal) {
  if (text.empty()) return;
  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, top_pad, 0.f, 0.f).gapSize(12.f), [&]() {
    renderThinHairline(pal.border_l1);
    renderCardText(text, 12.f, 19.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
  });
}

// 渲染卡片底栏 sm 按钮（高 28px，圆角 8px，字号 12px）
void renderCardActionBtn(const DshPalette& pal,
                         std::wstring_view label,
                         bool is_primary,
                         bool disabled,
                         std::function<void()> on_click) {
  const el::Color rest_bg = is_primary ? pal.btn_primary_fill : el::Color(0u);
  const el::Color hover_bg = is_primary ? pal.btn_primary_hover : pal.bg_hover;
  const el::Color active_bg = is_primary ? pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f) : pal.bg_active;
  const el::TokenId fg_tok = is_primary ? el::Tk::kColorBgPage : el::Tk::kColorTextPrimary;

  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().fixedHeight(28.f).padding(10.f, 0.f).opacity(disabled ? 0.4f : 1.f)
          .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      rest_bg, hover_bg, 8.f, el::Color(0u), 0.f,
      disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() { renderCardText(label, 12.f, 18.f, is_primary ? 500 : 400, fg_tok, {}, true); },
      active_bg, !disabled, disabled);
}

nlohmann::json buildCardActionDetails(const nlohmann::json& raw_details, const std::string& title) {
  nlohmann::json d = raw_details.is_object() ? raw_details : nlohmann::json::object();
  if (!title.empty()) d["title"] = title;
  return d;
}

std::vector<std::string> extractPendingBuilds(const nlohmann::json& data) {
  std::vector<std::string> out;
  if (!data.is_object() || !data.contains("pendingBuilds") || !data["pendingBuilds"].is_array()) return out;
  for (const auto& item : data["pendingBuilds"]) {
    if (item.is_string() && !item.get_ref<const std::string&>().empty()) out.push_back(item.get<std::string>());
  }
  return out;
}

// 按 statusKey(phase, data, installable) 映射状态文案
std::wstring_view resolveStatusCopy(const std::shared_ptr<AppController>& ctrl,
                                    std::string_view phase,
                                    const nlohmann::json& data,
                                    bool enabled,
                                    bool installable,
                                    bool has_pending_builds) {
  if (phase.empty()) {
    return enabled ? ctrl->tr(L"已在插件页开启，可查看详情了解运行状态",
                              L"Already selected in Plugins. Open details to check its runtime status.")
                   : std::wstring_view{};
  }
  if (phase == "failed" || phase == "error") {
    if (!installable) return ctrl->tr(L"启用失败。可重试或在插件页检查。", L"Could not enable. Retry or check Plugins.");
    if (has_pending_builds) {
      return ctrl->tr(
          L"以下包声明了安装脚本，默认未运行。允许后脚本将以你的权限在本机运行，仅对信任的包允许。",
          L"These packages have install scripts that did not run. Once allowed, they run with your permissions. Allow only packages you trust.");
    }
    return ctrl->tr(L"安装失败。可重试，或在「插件」页的「连接器」里安装。",
                    L"Could not install. Retry, or install it from Connectors in Plugins.");
  }
  if (phase == "dismissed") return ctrl->tr(L"已忽略", L"Dismissed");
  if (phase == "already-enabled") {
    return ctrl->tr(L"已在插件页开启，可查看详情了解运行状态",
                    L"Already selected in Plugins. Open details to check its runtime status.");
  }
  if (phase == "unconfirmed") {
    return ctrl->tr(L"无法确认插件是否已启用，可重试确认。",
                    L"Could not confirm whether the plugin was enabled. Retry to check.");
  }
  if (phase == "enabled") {
    return (llm::jsonStrOr(data, "application") == "restart-required")
               ? ctrl->tr(L"已保存，重启 DSH 后生效", L"Saved. Restart DSH to apply.")
               : ctrl->tr(L"已启用", L"Enabled");
  }
  return {};
}

// 按 failureKey(data, installable) 映射补充错误提示（连接器安装失败时避免重复提示）
std::wstring_view resolveFailureAlertCopy(const std::shared_ptr<AppController>& ctrl,
                                          std::string_view phase,
                                          const nlohmann::json& data,
                                          bool installable) {
  if (phase != "failed" && phase != "error") return {};
  const std::string err_code = llm::jsonStrOr(data, "errorCode");
  if (err_code.empty()) return {};
  if (err_code == "incompatible-version") {
    return ctrl->tr(L"插件与当前 DSH 版本不兼容，请更新 DSH 后重试。",
                    L"This plugin is incompatible with this DSH version. Update DSH and retry.");
  }
  if (!installable) {
    return ctrl->tr(L"无法启用插件，请打开详情检查错误后重试。",
                    L"Could not enable the plugin. Open its details to check the error and retry.");
  }
  return {};
}

}  // namespace

void renderOfficialPluginRecommendationCard(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const ChatDisplayItem& item,
    const plugin::ActionCardProposal& prop,
    const std::optional<plugin::ActionCardDecision>& decision,
    const DshPalette& pal) {
  (void)conn;
  (void)item;
  const std::string sid = ctrl->activeSessionId();
  auto ac_svc = ctrl->pluginManager().services().get<plugin::ActionCardsService>();

  // 1) 解析目标插件：优先匹配已注册清单，未安装/未注册官方连接器回退 officialConnectorsCatalog()
  const std::string raw_name = llm::jsonStrOr(prop.details, "name");
  std::string resolved_id = plugin::resolveOfficialPluginSpec(raw_name, &ctrl->pluginManager());
  if (resolved_id.empty()) resolved_id = plugin::resolveOfficialPluginSpec(raw_name, nullptr);

  const auto official_info =
      !resolved_id.empty() ? ctrl->pluginManager().getPluginInfo(resolved_id) : std::nullopt;
  const plugin::OfficialConnectorSpec* connector_spec =
      !resolved_id.empty() ? plugin::findOfficialConnectorById(resolved_id) : nullptr;
  if (connector_spec == nullptr && !raw_name.empty()) {
    connector_spec = plugin::findOfficialConnectorByPackage(raw_name);
    if (connector_spec != nullptr && resolved_id.empty()) resolved_id = connector_spec->id;
  }

  const bool is_official_connector =
      (connector_spec != nullptr) || (official_info.has_value() && official_info->manifest.official_connector);
  const bool is_installed = official_info.has_value() ? official_info->installed : false;
  const bool is_available = official_info.has_value() && is_installed;
  const bool is_enabled =
      is_available && (official_info->state == plugin::PluginState::Active || official_info->enabled_intent);
  const bool is_installable = is_official_connector && !is_installed &&
                              (connector_spec == nullptr || connector_spec->supported_on_current_platform());
  const bool is_unavailable = !is_available && !is_installable;

  std::string title_u8;
  std::string desc_u8;
  if (official_info.has_value()) {
    title_u8 = utf::wideToUtf8(translateUtf8Pair(official_info->manifest.name_zh, official_info->manifest.name_en));
    desc_u8 = utf::wideToUtf8(translateUtf8Pair(official_info->manifest.desc_zh, official_info->manifest.desc_en));
  }
  if (connector_spec != nullptr) {
    if (title_u8.empty()) {
      title_u8 = utf::wideToUtf8(translateUtf8Pair(connector_spec->title_zh, connector_spec->title_en));
    }
    if (desc_u8.empty()) {
      desc_u8 = utf::wideToUtf8(translateUtf8Pair(connector_spec->desc_zh, connector_spec->desc_en));
    }
  }
  if (title_u8.empty()) title_u8 = prop.title;
  if (desc_u8.empty()) desc_u8 = prop.brief;
  const std::wstring title_w = utf::utf8ToWide(title_u8);
  const std::wstring desc_w = utf::utf8ToWide(desc_u8);

  // 2) 5 状态矩阵判定（installable / installing / offered / enabled_connector / dismissed&failed 守卫）
  const std::string phase = decision.has_value() ? decision->phase : std::string{};
  const nlohmann::json dec_data =
      (decision.has_value() && decision->data.is_object()) ? decision->data : nlohmann::json::object();
  const bool is_installing = ac_svc && ac_svc->findInFlightVerb(sid, prop.card_id).has_value();
  const bool is_dismissed = (phase == "dismissed");
  const bool is_failed = (phase == "failed" || phase == "error");
  const bool is_settled = !phase.empty() && !is_failed && phase != "unconfirmed";
  const bool is_offered = !is_settled && !is_enabled;
  const bool show_enable_btn = is_offered && (is_available || is_installable);
  // dismissed / failed 守卫：永不展示「连接账号」
  const bool is_enabled_connector = is_official_connector && is_enabled && !is_dismissed && !is_failed;

  const std::vector<std::string> pending_builds =
      (is_installable && is_failed) ? extractPendingBuilds(dec_data) : std::vector<std::string>{};
  const std::wstring_view status_text =
      resolveStatusCopy(ctrl, phase, dec_data, is_enabled, is_installable, !pending_builds.empty());
  const std::wstring_view failure_alert = resolveFailureAlertCopy(ctrl, phase, dec_data, is_installable);

  el::ui::Key(fnv1a64("official_rec_card:" + prop.card_id), [&]() {
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 0.5f)
            .radius(16.f).clipContent(),
        [&]() {
          // 顶部信息条：左「推荐插件」+ 右「官方」
          el::ui::Row(
              el::Mod().fillMaxWidth().background(pal.bg_module_platform).padding(20.f, 10.f)
                  .gapSize(12.f).alignItems(el::Align::Center),
              [&]() {
                renderCardText(ctrl->tr(L"推荐插件", L"Recommended plugin"), 12.f, 18.f, 400,
                               el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f), true);
                renderCardText(ctrl->tr(L"官方", L"Official"), 12.f, 18.f, 400,
                               el::Tk::kColorTextSecondary, {}, true);
              });

          el::ui::Column(el::Mod().fillMaxWidth().padding(20.f, 20.f), [&]() {
            auto emitTitleDesc = [&]() {
              renderCardText(title_w, 16.f, 24.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
              if (!desc_w.empty()) {
                renderCardText(desc_w, 13.f, 22.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
              }
            };

            // 未安装连接器：纯文本不可点；已安装或普通官方插件：整块 120ms hover 跳详情页
            if (is_installable || resolved_id.empty()) {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), emitTitleDesc);
            } else {
              renderHoverSurface(
                  el::LayoutKind::Column,
                  el::Mod().fillMaxWidth().padding(8.f, 8.f).gapSize(8.f).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                  el::ui::makeActivatableHandler([ctrl, resolved_id]() { ctrl->openPluginsPage(resolved_id); }),
                  emitTitleDesc, pal.bg_active, true);
            }

            if (!is_enabled_connector) renderCardNoticeBlock(status_text, 16.f, pal);

            if (!pending_builds.empty()) {
              el::ui::Row(
                  el::Mod().fillMaxWidth().padding(0.f, 8.f, 0.f, 0.f).gapSize(6.f).wrapItems(true),
                  [&]() {
                    for (const auto& pkg : pending_builds) {
                      const std::wstring pkg_w = utf::utf8ToWide(pkg);
                      el::ui::Box(el::Mod().background(pal.bg_module_platform).radius(8.f).padding(8.f, 2.f), [&]() {
                        renderCardText(pkg_w, 12.f, 19.f, 400, el::Tk::kColorTextPrimary, {}, false, true);
                      });
                    }
                  });
            }

            renderCardNoticeBlock(failure_alert, 12.f, pal);
            if (!is_settled && is_unavailable) {
              renderCardNoticeBlock(ctrl->tr(L"这个插件当前无法启用，请在插件页检查。",
                                             L"This plugin cannot be enabled now. Check Plugins."),
                                    12.f, pal);
            }

            // 底栏 A：待决策态（installable / installing / offered）
            if (is_offered) {
              el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 16.f, 0.f, 0.f).gapSize(16.f), [&]() {
                renderThinHairline(pal.border_l1);
                el::ui::Row(
                    el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center),
                    [&]() {
                      renderCardText(ctrl->tr(L"启用后可在所有会话中使用",
                                              L"Available in all conversations when enabled"),
                                     12.f, 18.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
                      el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        renderCardActionBtn(
                            pal, ctrl->tr(L"暂不需要", L"Not now"), false, is_installing,
                            [ctrl, cid = prop.card_id, act = prop.action, title = title_u8, det = prop.details]() {
                              ctrl->actOnActionCard(cid, act, "dismiss", buildCardActionDetails(det, title));
                            });
                        if (show_enable_btn) {
                          const std::wstring_view primary_lbl =
                              is_installable
                                  ? (is_installing ? ctrl->tr(L"正在安装…", L"Installing…")
                                                   : ctrl->tr(L"安装并启用", L"Install and enable"))
                                  : (is_installing ? ctrl->tr(L"正在处理…", L"Working…")
                                                   : (phase.empty() ? ctrl->tr(L"启用", L"Enable")
                                                                    : ctrl->tr(L"重试启用", L"Retry enabling")));
                          renderCardActionBtn(
                              pal, primary_lbl, true, is_installing,
                              [ctrl, cid = prop.card_id, act = prop.action,
                               title = title_u8, det = prop.details]() {
                                ctrl->actOnActionCard(cid, act, "enable", buildCardActionDetails(det, title));
                              });
                        }
                      });
                    });
              });
            }

            // 底栏 B：官方连接器已启用且非 dismissed / failed -> 状态文案 + 「连接账号」跳详情页
            if (is_enabled_connector) {
              el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 16.f, 0.f, 0.f).gapSize(16.f), [&]() {
                renderThinHairline(pal.border_l1);
                el::ui::Row(
                    el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center),
                    [&]() {
                      if (!status_text.empty()) {
                        renderCardText(status_text, 12.f, 18.f, 400, el::Tk::kColorTextSecondary,
                                       el::Mod().growWeight(1.f));
                      } else {
                        el::ui::Box(el::Mod().growWeight(1.f));
                      }
                      renderCardActionBtn(pal, ctrl->tr(L"连接账号", L"Connect account"), true, false,
                                          [ctrl, resolved_id]() { ctrl->openPluginsPage(resolved_id); });
                    });
              });
            }
          });
        });
  });
}

}  // namespace dsh::ui
