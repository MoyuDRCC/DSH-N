#include "ui/views/settings/settings_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <string>
#include <vector>

namespace dsh::ui {

namespace {

bool isZeroDecimalBalance(std::string_view bal) noexcept {
  bool saw_digit = false;
  for (char c : bal) {
    if (c >= '1' && c <= '9') return false;
    if (c == '0') saw_digit = true;
  }
  return saw_digit || bal.empty();
}

std::wstring formatWalletList(const std::vector<account::WalletEntry>& wallets, bool include_zero) {
  std::wstring out;
  for (const auto& w : wallets) {
    if (!include_zero && isZeroDecimalBalance(w.balance)) continue;
    if (!out.empty()) out.append(L" + ");
    out.append(utf::utf8ToWide(account::DeepSeekAccountService::formatBalance(w.balance, w.currency)));
  }
  return out;
}

void renderOutlineLinkButton(const DshPalette& pal,
                             std::wstring_view label,
                             std::function<void()> on_click,
                             bool disabled = false) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(36.f)
          .minSize(58.f, 36.f)
          .padding(14.f, 0.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .opacity(disabled ? 0.5f : 1.f)
          .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
      el::Color(0u), disabled ? el::Color(0u) : pal.bg_hover, 12.f, pal.border_card, 0.5f,
      [on_click = std::move(on_click), disabled](el::Event& ev) {
        if (disabled) return false;
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (on_click) on_click();
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() {
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 14.f;
        el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &bf;
        el::ui::Text(tp);
      });
}

void renderMonochromePrimaryBtn(const DshPalette& pal,
                                std::wstring_view label,
                                std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(36.f)
          .minSize(64.f, 36.f)
          .padding(16.f, 0.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(el::CursorShape::Hand),
      pal.btn_primary_fill, pal.btn_primary_hover, 12.f, el::Color(0u), 0.f,
      [on_click = std::move(on_click)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (on_click) on_click();
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() {
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 14.f;
        bf.weight = 500;
        el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorBgPage};
        tp.fontSpec = &bf;
        el::ui::Text(tp);
      });
}

void renderPlatformBalanceFallbackLink(const std::shared_ptr<AppController>& ctrl,
                                       const DshPalette& pal) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().gapSize(4.f).padding(6.f, 3.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
      [ctrl](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          ctrl->openPlatformWebPath("/usage");
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() {
        el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
        uf.size = 13.f;
        el::ui::TextProps up{ctrl->tr(L"前往开放平台查看", L"View on Platform"),
                             el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        up.fontSpec = &uf;
        el::ui::Text(up);
        renderDshIcon(DshIcon::ExternalLink, 11.5f, pal.text_secondary);
      });
}

}  // namespace

void renderAccountSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto& snap = ctrl->accountSnapshot();
  const bool active_attempt =
      (snap.sign_in_phase == account::SignInPhase::Initializing ||
       snap.sign_in_phase == account::SignInPhase::WaitingBrowser ||
       snap.sign_in_phase == account::SignInPhase::Exchanging ||
       snap.sign_in_phase == account::SignInPhase::Committing);

  // 1) 未登录且无进行中登录请求：对齐原版 AccountSection.tsx 居中简洁登录引导视图
  if (!snap.signed_in && !active_attempt) {
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .minSize(0.f, 380.f)
            .padding(0.f, 48.f)
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center)
            .gapSize(20.f),
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
            tf.size = 14.f;
            tf.weight = 500;
            el::ui::TextProps tp{
                ctrl->tr(L"当前未登录 DeepSeek Harness 账号",
                         L"You are not signed in to DeepSeek Harness"),
                el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            tp.fontSpec = &tf;
            el::ui::Text(tp);

            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 12.f;
            el::ui::TextProps dp{
                ctrl->tr(L"登录 DeepSeek Harness 账号获取专属 API Key",
                         L"Sign in to DeepSeek Harness to get your dedicated API Key"),
                el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            el::ui::Text(dp);

            if (snap.sign_in_phase == account::SignInPhase::Failed ||
                snap.sign_in_phase == account::SignInPhase::Expired) {
              std::wstring err_msg =
                  (snap.sign_in_phase == account::SignInPhase::Expired)
                      ? std::wstring(ctrl->tr(L"登录链接已过期，请重试。",
                                              L"Sign-in session expired. Please try again."))
                      : std::wstring(ctrl->tr(L"登录失败，请重试。",
                                              L"Sign-in failed. Please try again."));
              if (!snap.sign_in_error_code.empty()) {
                err_msg += L" (" + utf::utf8ToWide(snap.sign_in_error_code) + L")";
              }
              el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
              ef.size = 12.f;
              el::ui::TextProps ep{err_msg, el::Tk::kFontBase, el::Tk::kColorDanger};
              ep.fontSpec = &ef;
              el::ui::Text(ep);
            }
          });

          // 对齐原版 AccountSection.tsx：原位发起浏览器登录并在卡片中展示等待态
          renderMonochromePrimaryBtn(pal, ctrl->tr(L"登录", L"Sign in"),
                                     [ctrl]() { ctrl->startAccountSignIn(true); });
        });
    return;
  }

  // 2) 已登录或正在登录态：对齐原版 AccountSection.tsx 双圆角卡片布局（r20, 0.5px 描边）
  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 8.f).gapSize(16.f), [&]() {
    // 卡片一：32x32 头像 + 名称/掩码联系方式 + 右侧「更多账号信息 ↗」（--dsw-radius-xl 20px / 0.5px 描边）
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_elevated)
            .border(pal.border_l4, 0.5f)
            .radius(20.f)
            .padding(16.f, 12.f)
            .gapSize(16.f)
            .alignItems(el::Align::Center),
        [&]() {
          el::ui::Row(
              el::Mod().growWeight(1.f).minSize(0.f, 44.f).gapSize(10.f).alignItems(el::Align::Center),
              [&]() {
                const std::wstring avatar_path =
                    snap.signed_in ? snap.local_avatar_path.wstring() : std::wstring{};
                renderAccountAvatarBadge(avatar_path, 32.f, ctrl->isDarkTheme());

                el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                  const std::wstring disp_name = snap.signed_in
                      ? ctrl->accountDisplayName()
                      : std::wstring(ctrl->tr(L"未登录", L"Not signed in"));
                  el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                  nf.size = 14.f;
                  nf.weight = 500;
                  el::ui::TextProps np{disp_name, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  np.fontSpec = &nf;
                  el::ui::Text(np);

                  std::wstring status_text;
                  if (snap.sign_in_phase == account::SignInPhase::Initializing) {
                    status_text = std::wstring(ctrl->tr(L"正在准备登录…", L"Starting sign-in…"));
                  } else if (snap.sign_in_phase == account::SignInPhase::WaitingBrowser) {
                    status_text = std::wstring(ctrl->tr(L"等待浏览器完成登录…", L"Waiting for browser sign-in…"));
                  } else if (snap.sign_in_phase == account::SignInPhase::Exchanging) {
                    status_text = std::wstring(ctrl->tr(L"正在验证授权…", L"Verifying authorization…"));
                  } else if (snap.sign_in_phase == account::SignInPhase::Committing) {
                    status_text = std::wstring(ctrl->tr(L"正在保存账号配置…", L"Saving account configuration…"));
                  } else if (snap.loading_profile && !snap.profile.has_value()) {
                    status_text = std::wstring(ctrl->tr(L"加载中…", L"Loading…"));
                  } else if (snap.profile.has_value() && !snap.profile->contact.empty()) {
                    status_text = utf::utf8ToWide(snap.profile->contact);
                  } else {
                    status_text = std::wstring(ctrl->tr(L"账号资料暂不可用", L"Account details are not available yet."));
                  }
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = 13.f;
                  el::ui::TextProps sp{status_text, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  sp.fontSpec = &sf;
                  el::ui::Text(sp);
                });
              });

          if (snap.signed_in) {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .gapSize(4.f)
                    .padding(8.f, 5.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                [ctrl](el::Event& ev) {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->openPlatformWebPath("/");
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                  lf.size = 13.f;
                  el::ui::TextProps lp{ctrl->tr(L"更多账号信息", L"More account information"),
                                       el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  lp.fontSpec = &lf;
                  el::ui::Text(lp);
                  renderDshIcon(DshIcon::ExternalLink, 12.f, pal.text_primary);
                });
          }
        });

    if (active_attempt) {
      const bool committing = (snap.sign_in_phase == account::SignInPhase::Committing);
      el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End).gapSize(10.f), [&]() {
        if (!snap.authorize_url.empty()) {
          renderOutlineLinkButton(pal, ctrl->tr(L"打开浏览器", L"Open browser"), [ctrl]() {
            ctrl->reopenAccountAuthorizeBrowser();
          });
        }
        renderOutlineLinkButton(
            pal, ctrl->tr(L"取消", L"Cancel"),
            [ctrl]() { ctrl->cancelAccountSignIn(); },
            committing);
      });
    }

    // 卡片二：钱包余额三段式卡片（--dsw-radius-xl 20px / 0.5px 描边）
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_elevated)
            .border(pal.border_l4, 0.5f)
            .radius(20.f)
            .padding(16.f, 12.f)
            .gapSize(8.f),
        [&]() {
          // 行 1：充值余额
          el::ui::Row(
              el::Mod().fillMaxWidth().minSize(0.f, 40.f).padding(0.f, 6.f).alignItems(el::Align::Center),
              [&]() {
                el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                lf.size = 13.f;
                el::ui::TextProps lp{ctrl->tr(L"充值余额", L"Topped-up balance"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                lp.fontSpec = &lf;
                el::ui::Text(lp, el::Mod().growWeight(1.f));

                const std::wstring normal_amt =
                    snap.balance.has_value() ? formatWalletList(snap.balance->normal_wallets, true) : std::wstring{};
                if (!snap.signed_in) {
                  el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                  uf.size = 13.f;
                  el::ui::TextProps up{ctrl->tr(L"登录后查看", L"Sign in to view"),
                                       el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  up.fontSpec = &uf;
                  el::ui::Text(up);
                } else if (snap.loading_balance && !snap.balance.has_value()) {
                  el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                  uf.size = 13.f;
                  el::ui::TextProps up{ctrl->tr(L"加载中…", L"Loading…"),
                                       el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  up.fontSpec = &uf;
                  el::ui::Text(up);
                } else if (!normal_amt.empty()) {
                  el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
                  vf.size = 18.f;
                  vf.weight = 500;
                  el::ui::TextProps vp{normal_amt, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  vp.fontSpec = &vf;
                  el::ui::Text(vp);
                } else {
                  renderPlatformBalanceFallbackLink(ctrl, pal);
                }
              });

          // 行 2：赠金余额（对齐原版：加载中或赠金 > 0 时展示）
          const std::wstring bonus_amt =
              snap.balance.has_value() ? formatWalletList(snap.balance->bonus_wallets, false) : std::wstring{};
          const bool show_bonus = snap.signed_in && (!snap.balance.has_value() || !bonus_amt.empty());
          if (show_bonus) {
            renderSettingsHairline(pal);
            el::ui::Row(
                el::Mod().fillMaxWidth().minSize(0.f, 40.f).padding(0.f, 6.f).alignItems(el::Align::Center),
                [&]() {
                  el::FontSpec blf = el::Tok::font(el::Tk::kFontBase);
                  blf.size = 13.f;
                  el::ui::TextProps blp{ctrl->tr(L"赠金余额", L"Granted balance"),
                                        el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  blp.fontSpec = &blf;
                  el::ui::Text(blp, el::Mod().growWeight(1.f));

                  if (!bonus_amt.empty()) {
                    el::FontSpec bvf = el::Tok::font(el::Tk::kFontBase);
                    bvf.size = 18.f;
                    bvf.weight = 500;
                    el::ui::TextProps bvp{bonus_amt, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    bvp.fontSpec = &bvf;
                    el::ui::Text(bvp);
                  } else if (snap.loading_balance && !snap.balance.has_value()) {
                    el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                    uf.size = 13.f;
                    el::ui::TextProps up{ctrl->tr(L"加载中…", L"Loading…"),
                                         el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                    up.fontSpec = &uf;
                    el::ui::Text(up);
                  } else {
                    renderPlatformBalanceFallbackLink(ctrl, pal);
                  }
                });
          }

          // 行 3：更多（左侧提示 + 右侧等高 36px「查询用量」与单色主按钮「充值」）
          renderSettingsHairline(pal);
          el::ui::Row(
              el::Mod().fillMaxWidth().minSize(0.f, 40.f).padding(0.f, 6.f).alignItems(el::Align::Center),
              [&]() {
                el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                mf.size = 13.f;
                el::ui::TextProps mp{ctrl->tr(L"更多", L"More"),
                                     el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                mp.fontSpec = &mf;
                el::ui::Text(mp, el::Mod().growWeight(1.f));

                el::ui::Row(el::Mod().gapSize(10.f).alignItems(el::Align::Center), [&]() {
                  renderOutlineLinkButton(pal, ctrl->tr(L"查询用量", L"View usage"), [ctrl]() {
                    ctrl->openPlatformWebPath("/usage");
                  });
                  renderMonochromePrimaryBtn(pal, ctrl->tr(L"充值", L"Top up"), [ctrl]() {
                    ctrl->openPlatformWebPath("/top_up");
                  });
                });
              });
        });
  });
}

}  // namespace dsh::ui
