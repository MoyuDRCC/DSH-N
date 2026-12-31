#include "ui/views/settings/settings_views.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/settings/settings_ssh_modals.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

namespace {

struct LastClickTrack {
  std::string host_id;
  int64_t time_ms = 0;
};

bool containsIgnoreCaseW(const std::wstring& haystack, const std::wstring& needle) {
  if (needle.empty()) return true;
  auto toLower = [](std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (wchar_t ch : sv) out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    return out;
  };
  return toLower(haystack).find(toLower(needle)) != std::wstring::npos;
}

std::wstring trWithValue(const std::shared_ptr<AppController>& ctrl, const wchar_t* zh, const wchar_t* en,
                          std::wstring_view token, std::wstring_view value) {
  std::wstring out(ctrl->tr(zh, en));
  const size_t pos = out.find(token);
  if (pos != std::wstring::npos) out.replace(pos, token.size(), value);
  return out;
}

std::wstring_view authKindLabel(const std::shared_ptr<AppController>& ctrl, const std::string& kind) {
  if (kind == "key") return ctrl->tr(L"密钥", L"Key");
  if (kind == "password") return ctrl->tr(L"密码", L"Password");
  return L"Agent";
}

// 统一圆角轻量徽章（对齐设置中心克制中性/语义微底色语言）
void renderMetaPill(const DshPalette& pal,
                    std::wstring_view text,
                    el::TokenId fg_tok,
                    el::Color bg = el::Color(0u)) {
  const el::Color fill = (bg.a() > 0) ? bg : pal.bg_module_platform;
  el::ui::Box(
      el::Mod().background(fill).radius(999.f).padding(7.f, 2.f),
      [&]() {
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 11.f;
        bf.weight = 500;
        el::ui::TextProps bp{text, el::Tk::kFontBase, fg_tok};
        bp.fontSpec = &bf;
        el::ui::Text(bp);
      });
}

// 统一 28x28 圆角图标动作按钮（常态中性灰，仅 hover 柔和显色，杜绝色块噪音）
void renderCardIconBtn(const DshPalette& pal,
                       DshIcon icon,
                       el::Color hover_icon_color,
                       el::Color hover_bg,
                       bool disabled,
                       std::wstring_view tooltip,
                       std::function<void()> on_click) {
  auto hovered = el::ui::UseState(false);
  auto body = [&]() {
    const bool hot = !disabled && hovered.get();
    el::ui::Row(
        el::Mod()
            .fixedWidth(28.f)
            .fixedHeight(28.f)
            .radius(8.f)
            .background(hot ? hover_bg : el::Color(0u))
            .opacity(disabled ? 0.38f : 1.f)
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center)
            .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
        [disabled, hovered, on_click = std::move(on_click)](el::Event& ev) mutable {
          if (ev.type == el::EventType::PointerEnter) {
            hovered.set(true);
            return false;
          }
          if (ev.type == el::EventType::PointerLeave) {
            hovered.set(false);
            return false;
          }
          if (!disabled && ev.type == el::EventType::PointerDown && ev.button == 0) {
            ev.stop();
            if (on_click) on_click();
            return true;
          }
          return false;
        },
        [&]() {
          renderDshIcon(icon, 14.f, hot ? hover_icon_color : pal.text_tertiary);
        });
  };

  if (!tooltip.empty()) {
    el::ui::TooltipProps tp;
    tp.text = tooltip;
    tp.placement = el::Placement::AboveCenter;
    tp.showAfter = 220;
    tp.showArrow = false;
    el::ui::Tooltip(tp, body);
  } else {
    body();
  }
}

// 32x32 终端图标瓦片 + 右下角 9px 带描边实时状态圆点
void renderHostStatusTile(const DshPalette& pal, el::Color dot_color) {
  el::ui::Stack(
      el::Mod().fixedWidth(34.f).fixedHeight(34.f),
      [&]() {
        el::ui::Box(
            el::Mod()
                .fixedWidth(32.f)
                .fixedHeight(32.f)
                .radius(10.f)
                .background(pal.bg_module_platform)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center),
            [&]() { renderDshIcon(DshIcon::TerminalPrompt, 15.f, pal.text_primary); });

        el::ui::Box(
            el::Mod()
                .fillMaxSize()
                .alignItems(el::Align::End)
                .justifyContent(el::Justify::End),
            [&]() {
              el::ui::Box(
                  el::Mod()
                      .fixedWidth(10.f)
                      .fixedHeight(10.f)
                      .radius(5.f)
                      .background(dot_color)
                      .border(pal.bg_elevated, 2.f));
            });
      });
}

}  // namespace

void renderSettingsSshSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto hosts = ctrl->listSshHosts();
  const auto active_conns = ctrl->listSshConnectionStates();
  const auto forwards = ctrl->listSshPortForwards();

  std::unordered_map<std::string, SshActiveConnectionUiView> active_map;
  active_map.reserve(active_conns.size());
  for (const auto& c : active_conns) active_map[c.host_id] = c;

  auto active_tab = el::ui::UseState(std::wstring(L"hosts"));
  auto search_query = el::ui::UseState(std::wstring{});
  auto last_click = el::ui::UseState(LastClickTrack{});
  auto editor_draft = el::ui::UseState(SshHostEditorDraft{});
  auto fp_modal = el::ui::UseState(SshFingerprintModalState{});
  auto delete_target = el::ui::UseState(std::string{});
  auto forward_draft = el::ui::UseState(SshForwardCreateDraft{});
  auto copied_fwd_id = el::ui::UseState(std::string{});

  auto openCreateHost = [editor_draft]() mutable {
    editor_draft.set(makeNewSshHostDraft());
  };

  auto openEditHost = [editor_draft](const compat::SshHostProfile& h) mutable {
    editor_draft.set(makeEditSshHostDraft(h));
  };

  auto openFingerprint = [ctrl, fp_modal](const compat::SshHostProfile& h) mutable {
    SshFingerprintModalState next;
    next.open = true;
    next.host_id = h.id;
    next.host_label = utf::utf8ToWide(h.id + " (" + h.host + ":" + std::to_string(h.port) + ")");
    auto res = ctrl->querySshHostFingerprints(h.id);
    if (res) {
      next.entries = std::move(res.value());
    } else {
      next.error = utf::utf8ToWide(res.error().message);
    }
    fp_modal.set(std::move(next));
  };

  auto openCreateForward = [ctrl, forward_draft]() mutable {
    SshForwardCreateDraft d;
    d.open = true;
    d.local_host = L"127.0.0.1";
    d.remote_host = L"127.0.0.1";
    const auto cur_hosts = ctrl->listSshHosts();
    if (!cur_hosts.empty()) d.host_id = utf::utf8ToWide(cur_hosts.front().id);
    forward_draft.set(std::move(d));
  };

  const std::wstring cur_tab = active_tab.get();
  const bool on_hosts_tab = (cur_tab != L"forwards");

  // 对齐「模型」页主间距 20px、标题 16px w500 + 副标题 14px placeholder
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(18.f), [&]() {
    // 1) 顶部标题与精炼说明（与相邻「模型」页完全一致）
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 16.f;
      hf.weight = 500;
      el::ui::TextProps hp{ctrl->tr(L"SSH 远程", L"SSH Remotes"),
                           el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      hp.fontSpec = &hf;
      el::ui::Text(hp);

      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
      sf.size = 13.5f;
      el::ui::TextProps sp{
          ctrl->tr(L"管理远程服务器连接，用于 SSH 工作区、AI 跨机工具与本地端口转发。",
                   L"Manage remote hosts for SSH workspaces, AI tools, and local port forwards."),
          el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      sp.fontSpec = &sf;
      el::ui::Text(sp, el::Mod().fillMaxWidth());
    });

    // 2) 原生 Segmented 分段切换 + 统一 28px 高度工具动作
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
      std::vector<el::ui::SegmentedOption> tab_opts = {
          {L"hosts",
           std::wstring(ctrl->tr(L"主机", L"Hosts")) + L" · " + std::to_wstring(hosts.size())},
          {L"forwards",
           std::wstring(ctrl->tr(L"端口转发", L"Forwards")) + L" · " + std::to_wstring(forwards.size())},
      };
      el::ui::SegmentedProps seg;
      seg.options = &tab_opts;
      seg.value = cur_tab;
      seg.onChange = [active_tab](std::wstring next) mutable { active_tab.set(std::move(next)); };
      el::ui::Segmented(seg);

      el::ui::Box(el::Mod().growWeight(1.f));

      if (on_hosts_tab) {
        renderSecondaryOutlineBtn(
            pal, ctrl->tr(L"同步 ~/.ssh/config", L"Sync ~/.ssh/config"), true, false,
            [ctrl]() { ctrl->syncSystemSshConfigUi(); });
      }
    });

    // 3) 主机列表视图（rowCard 圆角卡片 + 底部虚线添加槽）
    if (on_hosts_tab) {
      if (hosts.size() >= 4) {
        el::ui::InputProps sp;
        sp.value = search_query.get();
        sp.placeholder = ctrl->tr(L"搜索别名、主机地址或用户名…", L"Search alias, host, or user…");
        sp.size = el::ControlSize::Sm;
        sp.clearable = true;
        sp.prefixIcon = L"search";
        sp.onChange = [search_query](std::wstring v) mutable { search_query.set(std::move(v)); };
        el::ui::Input(sp, el::Mod().fillMaxWidth());
      }

      if (!hosts.empty()) {
        const std::wstring q = (hosts.size() >= 4) ? search_query.get() : std::wstring{};
        std::vector<const compat::SshHostProfile*> filtered;
        filtered.reserve(hosts.size());
        for (const auto& h : hosts) {
          const std::wstring id_w = utf::utf8ToWide(h.id);
          const std::wstring title_w = utf::utf8ToWide(h.title);
          const std::wstring ep_w = utf::utf8ToWide(h.user + "@" + h.host + ":" + std::to_string(h.port));
          if (containsIgnoreCaseW(id_w, q) || containsIgnoreCaseW(title_w, q) ||
              containsIgnoreCaseW(ep_w, q)) {
            filtered.push_back(&h);
          }
        }

        if (filtered.empty()) {
          el::ui::Box(
              el::Mod()
                  .fillMaxWidth()
                  .background(pal.bg_subtle)
                  .border(pal.border_l1, 0.5f)
                  .radius(20.f)
                  .padding(16.f, 24.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                mf.size = 13.f;
                el::ui::TextProps mp{ctrl->tr(L"没有匹配的 SSH 主机", L"No matching SSH hosts"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                mp.fontSpec = &mf;
                el::ui::Text(mp);
              });
        } else {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            for (const compat::SshHostProfile* hp : filtered) {
              const compat::SshHostProfile& h = *hp;
              const auto* tst = ctrl->findSshTestState(h.id);
              const auto ait = active_map.find(h.id);
              const auto& tofu_q = ctrl->pendingSshTofuQuestion();
              const bool awaiting_tofu =
                  tofu_q.has_value() && tofu_q->call_id == ("ssh_hostkey_" + h.id);
              const bool online = (ait != active_map.end() && ait->second.healthy);
              const bool testing = (tst != nullptr && tst->testing);
              const bool failed = (tst != nullptr && !tst->testing && !tst->ok);
              const bool show_footer = awaiting_tofu || testing || failed || online || (tst != nullptr && tst->ok);

              el::Color dot_color = pal.text_muted;
              if (awaiting_tofu) dot_color = pal.warning;
              else if (testing) dot_color = pal.accent;
              else if (online || (tst != nullptr && tst->ok)) dot_color = pal.success;
              else if (failed) dot_color = pal.danger;

              el::ui::Key(std::hash<std::string>{}("ssh-card:" + h.id), [&]() {
                auto card_hover = el::ui::UseState(false);
                const bool hot = card_hover.get();
                const el::Color border_col = hot ? pal.border_selected : pal.border_l4;

                el::ui::Column(
                    el::Mod()
                        .fillMaxWidth()
                        .background(pal.bg_elevated)
                        .border(border_col, 0.5f)
                        .radius(20.f)
                        .clipContent(),
                    [&]() {
                      // 卡片主体（双击快速编辑）
                      el::ui::Row(
                          el::Mod()
                              .fillMaxWidth()
                              .padding(14.f, 12.f)
                              .gapSize(12.f)
                              .alignItems(el::Align::Center)
                              .cursorShape(el::CursorShape::Hand),
                          [h, last_click, card_hover, openEditHost](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerEnter) {
                              card_hover.set(true);
                              return false;
                            }
                            if (ev.type == el::EventType::PointerLeave) {
                              card_hover.set(false);
                              return false;
                            }
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              const int64_t now = nowEpochMs();
                              const LastClickTrack prev = last_click.peek();
                              if (prev.host_id == h.id && (now - prev.time_ms) <= 420) {
                                last_click.set(LastClickTrack{});
                                openEditHost(h);
                              } else {
                                last_click.set(LastClickTrack{h.id, now});
                              }
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            renderHostStatusTile(pal, dot_color);

                            // 中间信息列：别名 + 胶囊标签 / 等宽 Endpoint
                            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                              el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                                const std::wstring alias_w = utf::utf8ToWide(h.id);
                                el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                                nf.size = 14.f;
                                nf.weight = 600;
                                el::ui::TextProps ntp{alias_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                ntp.fontSpec = &nf;
                                ntp.maxLines = 1;
                                ntp.ellipsis = true;
                                el::ui::Text(ntp);

                                renderMetaPill(pal, authKindLabel(ctrl, h.auth_kind),
                                               el::Tk::kColorTextSecondary);
                                if (h.agent_tool_enabled) {
                                  renderMetaPill(pal, L"AI", el::Tk::kColorPrimary, pal.accent_soft);
                                }
                                if (h.read_only) {
                                  renderMetaPill(pal, ctrl->tr(L"只读", L"RO"), el::Tk::kColorWarning);
                                }
                                if (h.from_ssh_config) {
                                  renderMetaPill(pal, L"ssh_config", el::Tk::kColorTextPlaceholder);
                                }
                              });

                              const std::string ep = (h.user.empty() ? "" : (h.user + "@")) + h.host +
                                                     ":" + std::to_string(h.port);
                              std::wstring ep_disp = utf::utf8ToWide(ep);
                              if (!h.title.empty() && h.title != h.id) {
                                ep_disp = utf::utf8ToWide(h.title) + L" · " + ep_disp;
                              }
                              el::FontSpec ef = el::Tok::font(el::Tk::kFontMono);
                              ef.size = 12.f;
                              el::ui::TextProps etp{ep_disp, el::Tk::kFontMono,
                                                    el::Tk::kColorTextPlaceholder};
                              etp.fontSpec = &ef;
                              etp.maxLines = 1;
                              etp.ellipsis = true;
                              el::ui::Text(etp, el::Mod().fillMaxWidth());
                            });

                            // 右侧克制操作组（对齐「模型」页 h=28 描边按钮 + 中性图标按钮）
                            el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                              renderSecondaryOutlineBtn(
                                  pal, ctrl->tr(L"工作区", L"Open"), true, false,
                                  [ctrl, id = h.id]() {
                                    ctrl->setSettingsOpen(false);
                                    ctrl->openSshWorkspaceModal(id);
                                  });

                              renderSecondaryOutlineBtn(
                                  pal, ctrl->tr(L"编辑", L"Edit"), true, false,
                                  [h, openEditHost]() mutable { openEditHost(h); });

                              el::ui::Row(el::Mod().gapSize(2.f).alignItems(el::Align::Center), [&]() {
                                renderCardIconBtn(
                                    pal, DshIcon::Refresh, pal.accent, pal.bg_hover, testing,
                                    testing ? ctrl->tr(L"正在测试连接…", L"Testing connection…")
                                            : ctrl->tr(L"测试连接", L"Test connection"),
                                    [ctrl, id = h.id]() { ctrl->testSshHostConnectionAsync(id); });

                                if (online) {
                                  renderCardIconBtn(
                                      pal, DshIcon::CloseCircle, pal.warning, pal.bg_hover, false,
                                      ctrl->tr(L"断开当前连接", L"Disconnect session"),
                                      [ctrl, id = h.id]() { ctrl->disconnectSshHostAsync(id); });
                                }

                                renderCardIconBtn(
                                    pal, DshIcon::ShieldPerm, pal.text_primary, pal.bg_hover, false,
                                    ctrl->tr(L"主机密钥指纹", L"Host key fingerprint"),
                                    [h, openFingerprint]() mutable { openFingerprint(h); });

                                if (!h.from_ssh_config) {
                                  renderCardIconBtn(
                                      pal, DshIcon::Trash, pal.danger, pal.hover_danger, false,
                                      ctrl->tr(L"删除主机", L"Delete host"),
                                      [delete_target, id = h.id]() mutable { delete_target.set(id); });
                                }
                              });
                            });
                          });

                      // 卡片状态底栏（克制分色：仅状态词带语义色，耗时与系统信息用中性灰）
                      if (show_footer) {
                        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
                        el::ui::Row(
                            el::Mod()
                                .fillMaxWidth()
                                .background(pal.bg_subtle)
                                .padding(14.f, 7.f)
                                .gapSize(8.f)
                                .alignItems(el::Align::Center),
                            [&]() {
                              std::wstring lead_text;
                              std::wstring detail_text;
                              el::TokenId lead_tok = el::Tk::kColorTextSecondary;

                              if (awaiting_tofu) {
                                lead_text = std::wstring(ctrl->tr(L"等待确认", L"Verify key"));
                                detail_text = std::wstring(
                                    ctrl->tr(L"请在弹窗中核对并信任 SSH 主机公钥指纹…",
                                             L"Verify and trust the SSH host key fingerprint in the dialog…"));
                                lead_tok = el::Tk::kColorWarning;
                              } else if (testing) {
                                lead_text = std::wstring(ctrl->tr(L"连接中", L"Testing"));
                                detail_text = std::wstring(
                                    ctrl->tr(L"正在建立 SSH 握手与 SFTP 通道…", L"Testing handshake & SFTP…"));
                                lead_tok = el::Tk::kColorPrimary;
                              } else if (failed) {
                                lead_text = std::wstring(ctrl->tr(L"连接失败", L"Failed"));
                                detail_text = tst->error;
                                lead_tok = el::Tk::kColorDanger;
                              } else if (online) {
                                lead_text = std::wstring(ctrl->tr(L"在线", L"Online"));
                                lead_tok = el::Tk::kColorSuccess;
                                if (tst != nullptr && tst->ok && tst->handshake_ms > 0) {
                                  detail_text = std::to_wstring(tst->handshake_ms) + L" ms";
                                }
                                if (tst != nullptr && !tst->remote_uname.empty()) {
                                  if (!detail_text.empty()) detail_text += L" · ";
                                  detail_text += tst->remote_uname;
                                }
                              } else if (tst != nullptr && tst->ok) {
                                lead_text = std::wstring(ctrl->tr(L"最近连通", L"Last ok"));
                                lead_tok = el::Tk::kColorSuccess;
                                detail_text = std::to_wstring(tst->handshake_ms) + L" ms";
                                if (!tst->remote_uname.empty()) detail_text += L" · " + tst->remote_uname;
                              }

                              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                              lf.size = 11.5f;
                              lf.weight = 500;
                              el::ui::TextProps ltp{lead_text, el::Tk::kFontBase, lead_tok};
                              ltp.fontSpec = &lf;
                              ltp.wrap = false;
                              el::ui::Text(ltp);

                              if (!detail_text.empty()) {
                                el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                                df.size = 11.5f;
                                el::ui::TextProps dtp{
                                    detail_text, el::Tk::kFontBase,
                                    failed ? el::Tk::kColorDanger : el::Tk::kColorTextPlaceholder};
                                dtp.fontSpec = &df;
                                dtp.maxLines = 1;
                                dtp.ellipsis = true;
                                el::ui::Text(dtp, el::Mod().growWeight(1.f));
                              } else {
                                el::ui::Box(el::Mod().growWeight(1.f));
                              }

                              if (online && ait->second.active_forwards > 0) {
                                const std::wstring fw_lbl =
                                    trWithValue(ctrl, L"转发 {count} 条", L"{count} forward(s)",
                                                L"{count}", std::to_wstring(ait->second.active_forwards));
                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod()
                                        .padding(7.f, 2.f)
                                        .alignItems(el::Align::Center)
                                        .cursorShape(el::CursorShape::Hand),
                                    pal.accent_soft, pal.bg_hover, 999.f, el::Color(0u), 0.f,
                                    [active_tab](el::Event& ev) mutable {
                                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                        active_tab.set(L"forwards");
                                        return true;
                                      }
                                      return false;
                                    },
                                    [&]() {
                                      el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
                                      ff.size = 11.f;
                                      ff.weight = 500;
                                      el::ui::TextProps ftp{fw_lbl, el::Tk::kFontBase, el::Tk::kColorPrimary};
                                      ftp.fontSpec = &ff;
                                      el::ui::Text(ftp);
                                    });
                              }
                            });
                      }
                    });
              });
            }
          });
        }
      }

      // 底部添加区：复用与「模型」页一致的虚线圆角槽按钮（radius=20, height=44）
      renderDashedSlotBox(
          pal, 20.f, 44.f, openCreateHost,
          [&]() {
            el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              renderVecIcon(L"plus", 14.f, pal.text_primary);
              el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
              bf.size = 14.f;
              el::ui::TextProps bp{ctrl->tr(L"添加 SSH 主机", L"Add SSH host"),
                                   el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              bp.fontSpec = &bf;
              el::ui::Text(bp);
            });
          });
    } else {
      // 4) 端口转发子视图（同样采用 rowCard 圆角卡片 + 虚线新建槽）
      if (!ctrl->sshForwardError().empty()) {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .background(pal.hover_danger)
                .border(pal.danger, 1.f)
                .radius(12.f)
                .padding(12.f, 8.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center),
            [&]() {
              el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
              ef.size = 12.f;
              el::ui::TextProps ep{ctrl->sshForwardError(), el::Tk::kFontBase, el::Tk::kColorDanger};
              ep.fontSpec = &ef;
              el::ui::Text(ep, el::Mod().growWeight(1.f));
              renderDangerTextBtn(pal, ctrl->tr(L"忽略", L"Dismiss"), true, false,
                                  [ctrl]() { ctrl->clearSshForwardError(); });
            });
      }

      if (forwards.empty()) {
        el::ui::Column(
            el::Mod()
                .fillMaxWidth()
                .background(pal.bg_subtle)
                .border(pal.border_l1, 0.5f)
                .radius(20.f)
                .padding(20.f, 26.f)
                .gapSize(6.f)
                .alignItems(el::Align::Center),
            [&]() {
              el::FontSpec etf = el::Tok::font(el::Tk::kFontBase);
              etf.size = 13.5f;
              etf.weight = 500;
              el::ui::TextProps etp{ctrl->tr(L"当前没有活跃的端口转发", L"No active port forwards"),
                                    el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              etp.fontSpec = &etf;
              el::ui::Text(etp);

              el::FontSpec esf = el::Tok::font(el::Tk::kFontBase);
              esf.size = 12.5f;
              el::ui::TextProps esp{
                  ctrl->tr(L"将远端数据库、Redis 或内网 Web 服务映射到本地回环端口，随主机断开自动释放。",
                           L"Map remote services to local loopback ports; auto-closed on disconnect."),
                  el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              esp.fontSpec = &esf;
              el::ui::Text(esp);
            });
      } else {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          for (const auto& f : forwards) {
            el::ui::Key(std::hash<std::string>{}("ssh-fwd:" + f.id), [&]() {
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .background(pal.bg_elevated)
                      .border(pal.border_l4, 0.5f)
                      .radius(20.f)
                      .padding(14.f, 12.f)
                      .gapSize(10.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    el::ui::Box(el::Mod().fixedWidth(8.f).fixedHeight(8.f).radius(4.f).background(pal.success));

                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                      const std::wstring mapping = f.local_addr + L"  →  " + f.remote_addr;
                      el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
                      mf.size = 12.5f;
                      mf.weight = 500;
                      el::ui::TextProps mtp{mapping, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                      mtp.fontSpec = &mf;
                      mtp.maxLines = 1;
                      mtp.ellipsis = true;
                      el::ui::Text(mtp);

                      el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        renderMetaPill(pal, utf::utf8ToWide(f.host_id), el::Tk::kColorPrimary, pal.accent_soft);
                        const std::wstring conn_txt =
                            trWithValue(ctrl, L"活跃连接 {count}", L"{count} active conn(s)",
                                        L"{count}", std::to_wstring(f.active_connections));
                        el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                        cf.size = 11.5f;
                        el::ui::TextProps ctp{conn_txt, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                        ctp.fontSpec = &cf;
                        el::ui::Text(ctp);
                      });
                    });

                    const bool just_copied = (copied_fwd_id.get() == f.id);
                    renderSecondaryOutlineBtn(
                        pal,
                        just_copied ? ctrl->tr(L"已复制", L"Copied") : ctrl->tr(L"复制地址", L"Copy"),
                        true, false,
                        [ctrl, addr = f.local_addr, id = f.id, copied_fwd_id]() mutable {
                          ctrl->copyToClipboard(addr);
                          copied_fwd_id.set(id);
                          el::postDelayed(1800.0, [copied_fwd_id, id]() mutable {
                            if (copied_fwd_id.valid() && copied_fwd_id.peek() == id) {
                              copied_fwd_id.set("");
                            }
                          });
                        });
                    renderDangerTextBtn(
                        pal, ctrl->tr(L"停止", L"Stop"), true, false,
                        [ctrl, id = f.id, copied_fwd_id]() mutable {
                          if (copied_fwd_id.peek() == id) copied_fwd_id.set("");
                          ctrl->closeSshPortForwardAsync(id);
                        });
                  });
            });
          }
        });
      }

      if (!hosts.empty()) {
        renderDashedSlotBox(
            pal, 20.f, 44.f, openCreateForward,
            [&]() {
              el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                renderVecIcon(L"plus", 14.f, pal.text_primary);
                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                bf.size = 14.f;
                el::ui::TextProps bp{ctrl->tr(L"新建本地端口转发", L"New local port forward"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                bp.fontSpec = &bf;
                el::ui::Text(bp);
              });
            });
      } else {
        el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
        hf.size = 12.f;
        el::ui::TextProps hp{
            ctrl->tr(L"请先在「主机」页签添加至少一台 SSH 主机，再创建本地端口转发。",
                     L"Add at least one SSH host in the Hosts tab before creating a local port forward."),
            el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        hp.fontSpec = &hf;
        el::ui::Text(hp, el::Mod().fillMaxWidth().padding(4.f, 4.f));
      }
    }
  });

  renderSshHostEditorDialog(ctrl, pal, editor_draft);
  renderSshFingerprintDialog(ctrl, pal, fp_modal);
  renderSshDeleteConfirmDialog(ctrl, pal, delete_target);
  renderSshForwardCreateDialog(ctrl, pal, hosts, forward_draft);
}

}  // namespace dsh::ui
