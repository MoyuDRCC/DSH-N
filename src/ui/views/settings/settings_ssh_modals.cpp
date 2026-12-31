#include "ui/views/settings/settings_ssh_modals.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/settings/settings_views.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

namespace {

std::wstring trWithValue(const std::shared_ptr<AppController>& ctrl, const wchar_t* zh, const wchar_t* en,
                          std::wstring_view token, std::wstring_view value) {
  std::wstring out(ctrl->tr(zh, en));
  const size_t pos = out.find(token);
  if (pos != std::wstring::npos) out.replace(pos, token.size(), value);
  return out;
}

bool parsePortStrict(const std::wstring& raw, uint16_t& out_port, bool allow_zero) {
  std::string s = utf::wideToUtf8(raw);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  if (s.empty()) {
    if (allow_zero) {
      out_port = 0;
      return true;
    }
    return false;
  }
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  const long val = std::strtol(s.c_str(), nullptr, 10);
  if ((allow_zero && val == 0) || (val >= 1 && val <= 65535)) {
    out_port = static_cast<uint16_t>(val);
    return true;
  }
  return false;
}

std::wstring buildAdvancedSummary(const SshHostEditorDraft& d, const std::shared_ptr<AppController>& ctrl) {
  std::vector<std::wstring> parts;
  if (!d.title.empty() && d.title != d.id) {
    parts.push_back(std::wstring(ctrl->tr(L"名称: ", L"Name: ")) + d.title);
  }
  if (!d.default_remote_dir.empty()) {
    parts.push_back(std::wstring(ctrl->tr(L"目录: ", L"Dir: ")) + d.default_remote_dir);
  }
  if (!d.proxy_jump.empty()) {
    parts.push_back(std::wstring(ctrl->tr(L"跳板: ", L"Jump: ")) + d.proxy_jump);
  }
  if (parts.empty()) return {};
  std::wstring joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) joined += L" · ";
    joined += parts[i];
  }
  return joined;
}

}  // namespace

SshHostEditorDraft makeNewSshHostDraft() {
  SshHostEditorDraft d;
  d.open = true;
  d.is_new = true;
  d.advanced_open = false;
  d.port = L"22";
  d.user = L"ubuntu";
  d.auth = L"agent";
  d.agent_tool_enabled = true;
  d.read_only = false;
  return d;
}

SshHostEditorDraft makeEditSshHostDraft(const compat::SshHostProfile& p) {
  SshHostEditorDraft d;
  d.open = true;
  d.is_new = false;
  d.advanced_open = false;
  d.id = utf::utf8ToWide(p.id);
  d.title = (p.title == p.id) ? std::wstring{} : utf::utf8ToWide(p.title);
  d.host = utf::utf8ToWide(p.host);
  d.port = std::to_wstring(p.port > 0 ? p.port : 22);
  d.user = utf::utf8ToWide(p.user);
  d.auth = utf::utf8ToWide(p.auth_kind.empty() ? "agent" : p.auth_kind);
  d.key_path = utf::utf8ToWide(p.identity_file);
  d.proxy_jump = utf::utf8ToWide(p.proxy_jump);
  d.default_remote_dir = utf::utf8ToWide(p.default_remote_dir);
  d.agent_tool_enabled = p.agent_tool_enabled;
  d.read_only = p.read_only;
  d.from_ssh_config = p.from_ssh_config;
  return d;
}

void renderSshHostEditorDialog(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               el::State<SshHostEditorDraft> draft_st) {
  const SshHostEditorDraft d = draft_st.get();
  const bool open = d.open;

  auto closeModal = [draft_st]() mutable {
    SshHostEditorDraft next = draft_st.peek();
    next.open = false;
    next.secret.clear();
    next.error.clear();
    draft_st.set(std::move(next));
  };

  auto saveDraft = [ctrl, draft_st](bool and_test) mutable {
    const SshHostEditorDraft cur = draft_st.peek();
    auto fail = [&](std::wstring_view msg) {
      SshHostEditorDraft next = cur;
      next.error = std::wstring(msg);
      draft_st.set(std::move(next));
    };

    const std::string id_u8 = utf::wideToUtf8(cur.id);
    if (!compat::SshHostStore::isValidHostId(id_u8)) {
      fail(ctrl->tr(L"别名不能为空，且仅允许字母、数字、点、下划线或连字符",
                    L"Alias is required and must match [A-Za-z0-9._-]+"));
      return;
    }
    if (cur.host.empty()) {
      fail(ctrl->tr(L"主机地址不能为空", L"Hostname or IP is required"));
      return;
    }
    uint16_t port_num = 22;
    if (!parsePortStrict(cur.port, port_num, false)) {
      fail(ctrl->tr(L"端口必须是 1-65535 的整数", L"Port must be an integer in 1-65535"));
      return;
    }
    if (cur.auth == L"key" && cur.key_path.empty()) {
      fail(ctrl->tr(L"密钥认证需要指定私钥文件路径", L"Private key path is required for key auth"));
      return;
    }

    compat::SshHostProfile p;
    p.id = id_u8;
    p.title = cur.title.empty() ? p.id : utf::wideToUtf8(cur.title);
    p.host = utf::wideToUtf8(cur.host);
    p.port = port_num;
    p.user = utf::wideToUtf8(cur.user);
    p.auth_kind = utf::wideToUtf8(cur.auth);
    p.identity_file = utf::wideToUtf8(cur.key_path);
    p.proxy_jump = utf::wideToUtf8(cur.proxy_jump);
    p.default_remote_dir = utf::wideToUtf8(cur.default_remote_dir);
    p.agent_tool_enabled = cur.agent_tool_enabled;
    p.read_only = cur.read_only;
    p.from_ssh_config = false;

    std::optional<std::string> sec_opt;
    if (!cur.secret.empty()) {
      sec_opt = utf::wideToUtf8(cur.secret);
    }

    auto res = ctrl->saveSshHostProfile(std::move(p), std::move(sec_opt));
    if (!res) {
      fail(utf::utf8ToWide(res.error().message));
      return;
    }

    const std::string saved_id = res->id;
    SshHostEditorDraft next = cur;
    next.open = false;
    next.secret.clear();
    next.error.clear();
    draft_st.set(std::move(next));

    if (and_test) {
      ctrl->testSshHostConnectionAsync(saved_id);
    }
  };

  const bool has_saved_secret =
      open && !d.is_new && ctrl->hasSshHostSecret(utf::wideToUtf8(d.id));

  el::ui::DialogProps dp;
  dp.title = d.is_new ? ctrl->tr(L"新建 SSH 主机", L"New SSH Host")
                      : ctrl->tr(L"编辑 SSH 主机", L"Edit SSH Host");
  dp.width = 540.f;
  dp.modal = true;
  dp.closeOnEsc = true;
  dp.draggable = true;
  dp.onClose = closeModal;

  el::ui::Dialog(
      dp,
      [&]() {
        if (!open) return;
        // 外层限高滚动容器：展开高级选项与私钥凭据时仍保障底栏按钮完全可见
        el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().maxSize(10000.f, 460.f), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 2.f, 4.f, 4.f).gapSize(12.f), [&]() {
          // 1) 别名（唯一标识）
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
            renderModelsFieldLabel(
                d.is_new ? ctrl->tr(L"别名（唯一标识）", L"Alias (Host ID)")
                         : ctrl->tr(L"别名（编辑态不可修改）", L"Alias (read-only)"),
                pal,
                ctrl->tr(L"仅限字母、数字、点、下划线或连字符，如 prod-api",
                         L"Letters, digits, '.', '_' or '-', e.g. prod-api"));
            el::ui::InputProps ip;
            ip.value = d.id;
            ip.placeholder = L"prod-api";
            ip.size = el::ControlSize::Md;
            ip.disabled = !d.is_new;
            ip.autoFocus = d.is_new;
            ip.onChange = [draft_st](std::wstring v) mutable {
              SshHostEditorDraft next = draft_st.peek();
              next.id = std::move(v);
              next.error.clear();
              draft_st.set(std::move(next));
            };
            el::ui::Input(ip, el::Mod().fillMaxWidth());
          });

          // 2) 主机地址 + 端口（3:1）
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            el::ui::Column(el::Mod().growWeight(3.f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"主机地址", L"Hostname / IP"), pal);
              el::ui::InputProps hp;
              hp.value = d.host;
              hp.placeholder = L"10.0.1.24 / example.com";
              hp.size = el::ControlSize::Md;
              hp.onChange = [draft_st](std::wstring v) mutable {
                SshHostEditorDraft next = draft_st.peek();
                next.host = std::move(v);
                next.error.clear();
                draft_st.set(std::move(next));
              };
              el::ui::Input(hp, el::Mod().fillMaxWidth());
            });

            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"端口", L"Port"), pal);
              el::ui::InputProps pp;
              pp.value = d.port;
              pp.placeholder = L"22";
              pp.size = el::ControlSize::Md;
              pp.onChange = [draft_st](std::wstring v) mutable {
                SshHostEditorDraft next = draft_st.peek();
                next.port = std::move(v);
                next.error.clear();
                draft_st.set(std::move(next));
              };
              el::ui::Input(pp, el::Mod().fillMaxWidth());
            });
          });

          // 3) 用户名 + 认证方式（1:1）
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"用户名", L"Username"), pal);
              el::ui::InputProps up;
              up.value = d.user;
              up.placeholder = L"ubuntu";
              up.size = el::ControlSize::Md;
              up.onChange = [draft_st](std::wstring v) mutable {
                SshHostEditorDraft next = draft_st.peek();
                next.user = std::move(v);
                draft_st.set(std::move(next));
              };
              el::ui::Input(up, el::Mod().fillMaxWidth());
            });

            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"认证方式", L"Authentication"), pal);
              static thread_local std::vector<el::ui::SelectOption> auth_opts;
              auth_opts = {
                  {std::wstring(ctrl->tr(L"SSH Agent", L"SSH Agent")), L"agent"},
                  {std::wstring(ctrl->tr(L"密钥（私钥文件）", L"Private Key")), L"key"},
                  {std::wstring(ctrl->tr(L"密码", L"Password")), L"password"},
              };
              el::ui::SelectProps sp;
              sp.value = d.auth;
              sp.size = el::ControlSize::Md;
              sp.options = &auth_opts;
              sp.onChange = [draft_st](std::wstring v) mutable {
                SshHostEditorDraft next = draft_st.peek();
                // 切换认证方式时清空未保存的密钥/密码草稿，防止密码意外串入私钥口令
                if (next.auth != v) next.secret.clear();
                next.auth = std::move(v);
                draft_st.set(std::move(next));
              };
              el::ui::Select(sp, el::Mod().fillMaxWidth());
            });
          });

          // 4) 动态凭据行
          if (d.auth == L"key") {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                renderModelsFieldLabel(ctrl->tr(L"私钥路径", L"Private Key Path"), pal);
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                  el::ui::InputProps kp;
                  kp.value = d.key_path;
                  kp.placeholder = L"~/.ssh/id_ed25519";
                  kp.size = el::ControlSize::Md;
                  kp.onChange = [draft_st](std::wstring v) mutable {
                    SshHostEditorDraft next = draft_st.peek();
                    next.key_path = std::move(v);
                    draft_st.set(std::move(next));
                  };
                  el::ui::Input(kp, el::Mod().growWeight(1.f));

                  renderSecondaryOutlineBtn(
                      pal, ctrl->tr(L"浏览…", L"Browse…"), true, false,
                      [ctrl, draft_st]() mutable {
                        const std::wstring picked = ctrl->pickSshIdentityFile();
                        if (!picked.empty()) {
                          SshHostEditorDraft next = draft_st.peek();
                          next.key_path = picked;
                          draft_st.set(std::move(next));
                        }
                      });
                });
              });

              el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                renderModelsFieldLabel(
                    has_saved_secret ? ctrl->tr(L"私钥口令（留空保留原值）", L"Passphrase (blank to keep)")
                                     : ctrl->tr(L"私钥口令（可选）", L"Passphrase (optional)"),
                    pal);
                el::ui::InputProps pp;
                pp.value = d.secret;
                pp.password = true;
                pp.showPassword = true;
                pp.size = el::ControlSize::Md;
                pp.placeholder = has_saved_secret
                                     ? ctrl->tr(L"已加密保存，留空保持不变", L"Saved; leave empty to keep")
                                     : ctrl->tr(L"无口令可留空", L"Leave blank if unencrypted");
                pp.onChange = [draft_st](std::wstring v) mutable {
                  SshHostEditorDraft next = draft_st.peek();
                  next.secret = std::move(v);
                  draft_st.set(std::move(next));
                };
                el::ui::Input(pp, el::Mod().fillMaxWidth());
              });
            });
          } else if (d.auth == L"password") {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
              renderModelsFieldLabel(
                  has_saved_secret ? ctrl->tr(L"密码（留空保留原值）", L"Password (blank to keep)")
                                   : ctrl->tr(L"登录密码", L"Password"),
                  pal,
                  ctrl->tr(L"仅加密保存在系统凭据库，不会明文写入配置文件",
                           L"Encrypted in CredentialStore; never stored in plaintext"));
              el::ui::InputProps pw;
              pw.value = d.secret;
              pw.password = true;
              pw.showPassword = true;
              pw.size = el::ControlSize::Md;
              pw.placeholder = has_saved_secret
                                   ? ctrl->tr(L"已加密保存，留空保持不变", L"Encrypted; leave empty to keep")
                                   : ctrl->tr(L"输入 SSH 登录密码…", L"Enter SSH password…");
              pw.onChange = [draft_st](std::wstring v) mutable {
                SshHostEditorDraft next = draft_st.peek();
                next.secret = std::move(v);
                draft_st.set(std::move(next));
              };
              el::ui::Input(pw, el::Mod().fillMaxWidth());
            });
          } else {
            el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
            af.size = 12.f;
            el::ui::TextProps atp{
                ctrl->tr(L"将自动复用本机 OpenSSH Agent / Pageant（SSH_AUTH_SOCK）中的已加载密钥。",
                         L"Automatically uses identities loaded in OpenSSH Agent / Pageant."),
                el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            atp.fontSpec = &af;
            el::ui::Text(atp, el::Mod().fillMaxWidth());
          }

          // 5) 可折叠「高级选项」（显示名称、默认远端目录、ProxyJump）
          const std::wstring adv_summary = buildAdvancedSummary(d, ctrl);
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(30.f)
                  .padding(6.f, 0.f)
                  .gapSize(6.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
              [draft_st](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  SshHostEditorDraft next = draft_st.peek();
                  next.advanced_open = !next.advanced_open;
                  draft_st.set(std::move(next));
                  return true;
                }
                return false;
              },
              [&]() {
                renderDshIcon(d.advanced_open ? DshIcon::ChevronDown : DshIcon::ChevronRight,
                              13.f, pal.text_secondary);
                el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                lf.size = 12.5f;
                lf.weight = 500;
                el::ui::TextProps ltp{ctrl->tr(L"高级选项", L"Advanced options"),
                                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                ltp.fontSpec = &lf;
                el::ui::Text(ltp);

                if (!d.advanced_open && !adv_summary.empty()) {
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = 11.5f;
                  el::ui::TextProps stp{adv_summary, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                  stp.fontSpec = &sf;
                  stp.maxLines = 1;
                  stp.ellipsis = true;
                  el::ui::Text(stp, el::Mod().growWeight(1.f));
                }
              });

          if (d.advanced_open) {
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .radius(10.f)
                    .padding(12.f, 10.f)
                    .gapSize(10.f),
                [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                      renderModelsFieldLabel(ctrl->tr(L"显示名称（可选）", L"Display Name"), pal);
                      el::ui::InputProps np;
                      np.value = d.title;
                      np.placeholder = ctrl->tr(L"默认与别名相同", L"Defaults to alias");
                      np.size = el::ControlSize::Md;
                      np.onChange = [draft_st](std::wstring v) mutable {
                        SshHostEditorDraft next = draft_st.peek();
                        next.title = std::move(v);
                        draft_st.set(std::move(next));
                      };
                      el::ui::Input(np, el::Mod().fillMaxWidth());
                    });

                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                      renderModelsFieldLabel(ctrl->tr(L"默认远端目录", L"Default Remote Dir"), pal);
                      el::ui::InputProps dp2;
                      dp2.value = d.default_remote_dir;
                      dp2.placeholder = L"/home/ubuntu";
                      dp2.size = el::ControlSize::Md;
                      dp2.onChange = [draft_st](std::wstring v) mutable {
                        SshHostEditorDraft next = draft_st.peek();
                        next.default_remote_dir = std::move(v);
                        draft_st.set(std::move(next));
                      };
                      el::ui::Input(dp2, el::Mod().fillMaxWidth());
                    });
                  });

                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                    renderModelsFieldLabel(
                        ctrl->tr(L"跳板机 ProxyJump（可选）", L"ProxyJump Bastion"), pal,
                        ctrl->tr(L"填写另一台已配置主机别名或 ~/.ssh/config Host",
                                 L"Another configured host alias or ~/.ssh/config Host"));
                    el::ui::InputProps jp;
                    jp.value = d.proxy_jump;
                    jp.placeholder = L"bastion-jump";
                    jp.size = el::ControlSize::Md;
                    jp.onChange = [draft_st](std::wstring v) mutable {
                      SshHostEditorDraft next = draft_st.peek();
                      next.proxy_jump = std::move(v);
                      draft_st.set(std::move(next));
                    };
                    el::ui::Input(jp, el::Mod().fillMaxWidth());
                  });
                });
          }

          // 6) 圆角模块容器包裹安全开关（对齐设置中心 module_platform 质感）
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .background(pal.bg_module_platform)
                  .radius(12.f)
                  .padding(14.f, 10.f)
                  .gapSize(20.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::ui::TooltipProps ai_tip;
                ai_tip.text = ctrl->tr(
                    L"开启后，普通本地会话中的 Agent 可调用 ssh_* 跨机工具访问此主机",
                    L"Allows local session Agents to invoke ssh_* tools against this host");
                ai_tip.showArrow = false;
                el::ui::Tooltip(ai_tip, [&]() {
                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    renderMonochromeSwitch(pal, d.agent_tool_enabled, false, [draft_st](bool v) mutable {
                      SshHostEditorDraft next = draft_st.peek();
                      next.agent_tool_enabled = v;
                      draft_st.set(std::move(next));
                    });
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                    tf.size = 13.f;
                    tf.weight = 500;
                    el::ui::TextProps tp{ctrl->tr(L"允许 AI 工具连接", L"Allow AI tools"),
                                         el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    tp.fontSpec = &tf;
                    el::ui::Text(tp);
                  });
                });

                el::ui::TooltipProps ro_tip;
                ro_tip.text = ctrl->tr(
                    L"禁止 SFTP 写入与文件上传，并强制对每次远程命令执行弹出人工审批",
                    L"Blocks SFTP writes/uploads and requires manual approval for every remote command");
                ro_tip.showArrow = false;
                el::ui::Tooltip(ro_tip, [&]() {
                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    renderMonochromeSwitch(pal, d.read_only, false, [draft_st](bool v) mutable {
                      SshHostEditorDraft next = draft_st.peek();
                      next.read_only = v;
                      draft_st.set(std::move(next));
                    });
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                    tf.size = 13.f;
                    tf.weight = 500;
                    el::ui::TextProps tp{ctrl->tr(L"只读保护锁", L"Read-only lock"),
                                         el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    tp.fontSpec = &tf;
                    el::ui::Text(tp);
                  });
                });
              });

          if (!d.error.empty()) {
            el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
            ef.size = 12.f;
            el::ui::TextProps ep{d.error, el::Tk::kFontBase, el::Tk::kColorDanger};
            ep.fontSpec = &ef;
            el::ui::Text(ep, el::Mod().fillMaxWidth());
          }
        });
        });
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          renderSecondaryOutlineBtn(
              pal, ctrl->tr(L"保存并测试", L"Save & Test"), false, false,
              [saveDraft]() mutable { saveDraft(true); });
          el::ui::Box(el::Mod().growWeight(1.f));
          renderSecondaryOutlineBtn(
              pal, ctrl->tr(L"取消", L"Cancel"), false, false, closeModal);
          renderPrimaryActionBtn(
              pal, ctrl->tr(L"保存", L"Save"), false,
              [saveDraft]() mutable { saveDraft(false); });
        });
      });
}

void renderSshFingerprintDialog(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::State<SshFingerprintModalState> fp_st) {
  const SshFingerprintModalState s = fp_st.get();
  const bool open = s.open;

  auto closeModal = [fp_st]() mutable {
    SshFingerprintModalState next = fp_st.peek();
    next.open = false;
    fp_st.set(std::move(next));
  };

  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"已知主机密钥", L"Known Host Keys");
  dp.width = 480.f;
  dp.modal = true;
  dp.closeOnEsc = true;
  dp.closeOnClickModal = true;
  dp.draggable = true;
  dp.onClose = closeModal;

  el::ui::Dialog(
      dp,
      [&]() {
        if (!open) return;
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderDshIcon(DshIcon::ShieldPerm, 15.f, pal.accent);
            el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
            hf.size = 13.5f;
            hf.weight = 600;
            el::ui::TextProps htp{s.host_label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            htp.fontSpec = &hf;
            el::ui::Text(htp);
          });

          if (!s.error.empty()) {
            el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
            ef.size = 12.f;
            el::ui::TextProps ep{s.error, el::Tk::kFontBase, el::Tk::kColorDanger};
            ep.fontSpec = &ef;
            el::ui::Text(ep, el::Mod().fillMaxWidth());
          } else if (s.entries.empty()) {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .radius(10.f)
                    .padding(12.f, 10.f),
                [&]() {
                  el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                  nf.size = 12.5f;
                  el::ui::TextProps ntp{
                      ctrl->tr(L"~/.ssh/known_hosts 中尚未记录该主机公钥，首次连接时将弹出指纹确认。",
                               L"No host key recorded in ~/.ssh/known_hosts yet; you will be prompted on first connect."),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  ntp.fontSpec = &nf;
                  el::ui::Text(ntp, el::Mod().fillMaxWidth());
                });
          } else {
            for (const auto& entry : s.entries) {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                el::FontSpec af = el::Tok::font(el::Tk::kFontMono);
                af.size = 11.5f;
                const std::wstring header = entry.algorithm + L"  ·  " + entry.host_pattern;
                el::ui::TextProps atp{header, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                atp.fontSpec = &af;
                el::ui::Text(atp);

                el::ui::InputProps fp_in;
                fp_in.value = entry.fingerprint;
                fp_in.readonly = true;
                fp_in.size = el::ControlSize::Md;
                el::ui::Input(fp_in, el::Mod().fillMaxWidth());
              });
            }
          }

          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 11.5f;
          el::ui::TextProps tip{
              ctrl->tr(L"仅在目标主机重装系统或更换 SSH 密钥后才需要清除记录，清除后下次连接将重新校验指纹。",
                       L"Clear only after a server reinstall or key rotation; next connection will re-verify TOFU."),
              el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          tip.fontSpec = &tf;
          el::ui::Text(tip, el::Mod().fillMaxWidth());
        });
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).justifyContent(el::Justify::End), [&]() {
          if (!s.entries.empty()) {
            renderDangerOutlineBtn(
                pal, ctrl->tr(L"清除记录", L"Clear Keys"), false,
                [ctrl, fp_st, host_id = s.host_id]() mutable {
                  auto res = ctrl->forgetSshHostFingerprints(host_id);
                  SshFingerprintModalState next = fp_st.peek();
                  if (!res) {
                    next.error = utf::utf8ToWide(res.error().message);
                  } else {
                    next.entries.clear();
                    next.error.clear();
                  }
                  fp_st.set(std::move(next));
                });
          }
          renderPrimaryActionBtn(pal, ctrl->tr(L"关闭", L"Close"), false, closeModal);
        });
      });
}

void renderSshDeleteConfirmDialog(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  el::State<std::string> delete_host_id_st) {
  const std::string host_id = delete_host_id_st.get();
  const bool open = !host_id.empty();

  const std::wstring id_w = utf::utf8ToWide(host_id);
  const std::wstring title_w =
      trWithValue(ctrl, L"删除主机 {id}？", L"Delete host {id}?", L"{id}", id_w);
  el::ui::DialogProps dp;
  dp.title = title_w;
  dp.width = 440.f;
  dp.modal = true;
  dp.closeOnEsc = true;
  dp.onClose = [delete_host_id_st]() mutable { delete_host_id_st.set(""); };

  el::ui::Dialog(
      dp,
      [&]() {
        if (!open) return;
        const std::wstring desc = trWithValue(
            ctrl,
            L"删除 {id} 将移除该主机配置、断开活跃连接与端口转发，并同步清除已保存的加密凭据。",
            L"Deleting {id} removes its profile, closes active connections/forwards, and deletes stored credentials.",
            L"{id}", id_w);
        el::ui::TextProps tp{desc, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        el::ui::Text(tp, el::Mod().fillMaxWidth());
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          renderSecondaryOutlineBtn(pal, ctrl->tr(L"取消", L"Cancel"), false, false,
                                    [delete_host_id_st]() mutable { delete_host_id_st.set(""); });
          renderDangerOutlineBtn(
              pal, ctrl->tr(L"确认删除", L"Delete"), false,
              [ctrl, host_id, delete_host_id_st]() mutable {
                ctrl->deleteSshHostProfile(host_id);
                delete_host_id_st.set("");
              });
        });
      });
}

void renderSshForwardCreateDialog(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  const std::vector<compat::SshHostProfile>& hosts,
                                  el::State<SshForwardCreateDraft> fwd_st) {
  const SshForwardCreateDraft f = fwd_st.get();
  const bool open = f.open;

  auto closeModal = [fwd_st]() mutable {
    SshForwardCreateDraft next = fwd_st.peek();
    next.open = false;
    next.error.clear();
    fwd_st.set(std::move(next));
  };

  auto submitForward = [ctrl, fwd_st]() mutable {
    const SshForwardCreateDraft cur = fwd_st.peek();
    if (cur.host_id.empty()) {
      SshForwardCreateDraft next = cur;
      next.error = std::wstring(ctrl->tr(L"请选择目标 SSH 主机", L"Please select an SSH host"));
      fwd_st.set(std::move(next));
      return;
    }
    uint16_t remote_port = 0;
    if (!parsePortStrict(cur.remote_port, remote_port, false)) {
      SshForwardCreateDraft next = cur;
      next.error = std::wstring(ctrl->tr(L"远端端口必须是 1-65535 的整数", L"Remote port must be 1-65535"));
      fwd_st.set(std::move(next));
      return;
    }
    uint16_t local_port = 0;
    if (!parsePortStrict(cur.local_port, local_port, true)) {
      SshForwardCreateDraft next = cur;
      next.error = std::wstring(ctrl->tr(L"本地端口必须是 0-65535（留空或 0 自动分配）",
                                         L"Local port must be 0-65535 (blank or 0 for auto)"));
      fwd_st.set(std::move(next));
      return;
    }

    const std::string host_id = utf::wideToUtf8(cur.host_id);
    const std::string lhost = cur.local_host.empty() ? "127.0.0.1" : utf::wideToUtf8(cur.local_host);
    const std::string rhost = cur.remote_host.empty() ? "127.0.0.1" : utf::wideToUtf8(cur.remote_host);
    ctrl->openSshPortForwardAsync(
        host_id, lhost, local_port, rhost, remote_port,
        [fwd_st](bool ok, std::wstring err) mutable {
          if (!fwd_st.valid()) return;
          SshForwardCreateDraft next = fwd_st.peek();
          if (ok) {
            next.open = false;
            next.error.clear();
          } else {
            next.error = std::move(err);
          }
          fwd_st.set(std::move(next));
        });
  };

  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"新建本地端口转发", L"New Local Port Forward");
  dp.width = 480.f;
  dp.modal = true;
  dp.closeOnEsc = true;
  dp.draggable = true;
  dp.onClose = closeModal;

  el::ui::Dialog(
      dp,
      [&]() {
        if (!open) return;
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
            renderModelsFieldLabel(ctrl->tr(L"SSH 主机", L"SSH Host"), pal);
            static thread_local std::vector<el::ui::SelectOption> host_opts;
            host_opts.clear();
            host_opts.reserve(hosts.size());
            for (const auto& h : hosts) {
              const std::string lbl = h.id + " — " + (h.user.empty() ? "" : (h.user + "@")) + h.host;
              host_opts.push_back({utf::utf8ToWide(lbl), utf::utf8ToWide(h.id)});
            }
            el::ui::SelectProps sp;
            sp.value = f.host_id;
            sp.size = el::ControlSize::Md;
            sp.options = &host_opts;
            sp.onChange = [fwd_st](std::wstring v) mutable {
              SshForwardCreateDraft next = fwd_st.peek();
              next.host_id = std::move(v);
              next.error.clear();
              fwd_st.set(std::move(next));
            };
            el::ui::Select(sp, el::Mod().fillMaxWidth());
          });

          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            el::ui::Column(el::Mod().growWeight(2.2f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"远端目标地址", L"Remote Target Host"), pal);
              el::ui::InputProps rh;
              rh.value = f.remote_host;
              rh.placeholder = L"127.0.0.1";
              rh.size = el::ControlSize::Md;
              rh.onChange = [fwd_st](std::wstring v) mutable {
                SshForwardCreateDraft next = fwd_st.peek();
                next.remote_host = std::move(v);
                fwd_st.set(std::move(next));
              };
              el::ui::Input(rh, el::Mod().fillMaxWidth());
            });
            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"远端端口", L"Remote Port"), pal);
              el::ui::InputProps rp;
              rp.value = f.remote_port;
              rp.placeholder = L"5432";
              rp.size = el::ControlSize::Md;
              rp.autoFocus = true;
              rp.onChange = [fwd_st](std::wstring v) mutable {
                SshForwardCreateDraft next = fwd_st.peek();
                next.remote_port = std::move(v);
                next.error.clear();
                fwd_st.set(std::move(next));
              };
              el::ui::Input(rp, el::Mod().fillMaxWidth());
            });
          });

          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            el::ui::Column(el::Mod().growWeight(2.2f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"本地监听地址", L"Local Bind Host"), pal);
              el::ui::InputProps lh;
              lh.value = f.local_host;
              lh.placeholder = L"127.0.0.1";
              lh.size = el::ControlSize::Md;
              lh.onChange = [fwd_st](std::wstring v) mutable {
                SshForwardCreateDraft next = fwd_st.peek();
                next.local_host = std::move(v);
                fwd_st.set(std::move(next));
              };
              el::ui::Input(lh, el::Mod().fillMaxWidth());
            });
            el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"本地端口", L"Local Port"), pal,
                                     ctrl->tr(L"留空或填 0 将自动分配可用本地端口",
                                              L"Leave blank or 0 to auto-assign a free port"));
              el::ui::InputProps lp;
              lp.value = f.local_port;
              lp.placeholder = ctrl->tr(L"自动", L"Auto");
              lp.size = el::ControlSize::Md;
              lp.onChange = [fwd_st](std::wstring v) mutable {
                SshForwardCreateDraft next = fwd_st.peek();
                next.local_port = std::move(v);
                next.error.clear();
                fwd_st.set(std::move(next));
              };
              el::ui::Input(lp, el::Mod().fillMaxWidth());
            });
          });

          if (!f.error.empty()) {
            el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
            ef.size = 12.f;
            el::ui::TextProps ep{f.error, el::Tk::kFontBase, el::Tk::kColorDanger};
            ep.fontSpec = &ef;
            el::ui::Text(ep, el::Mod().fillMaxWidth());
          }
        });
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).justifyContent(el::Justify::End), [&]() {
          renderSecondaryOutlineBtn(pal, ctrl->tr(L"取消", L"Cancel"), false, false, closeModal);
          renderPrimaryActionBtn(
              pal,
              ctrl->isSshForwardBusy() ? ctrl->tr(L"开启中…", L"Opening…")
                                       : ctrl->tr(L"开启转发", L"Start Forward"),
              ctrl->isSshForwardBusy(), submitForward);
        });
      });
}

}  // namespace dsh::ui
