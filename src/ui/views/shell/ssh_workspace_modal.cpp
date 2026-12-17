#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

uint64_t fnv1a64(std::wstring_view s) noexcept {
  uint64_t h = 14695981039346656037ull;
  for (wchar_t c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ull;
  }
  return h;
}

std::wstring_view sshStageLabel(exec::ssh::SshConnectStage stage, bool en) noexcept {
  using S = exec::ssh::SshConnectStage;
  switch (stage) {
    case S::Resolve: return en ? L"Resolving host configuration…" : L"正在解析主机配置…";
    case S::Connect: return en ? L"Connecting to remote host…" : L"正在建立网络连接…";
    case S::Handshake: return en ? L"Completing SSH handshake and host key check…" : L"正在进行 SSH 握手与密钥核验…";
    case S::Auth: return en ? L"Authenticating session…" : L"正在进行身份认证…";
    case S::Sftp: return en ? L"Initializing SFTP subsystem…" : L"正在初始化 SFTP 子系统…";
    case S::Ready: return en ? L"Connection ready, loading directory…" : L"连接已就绪，正在读取目录…";
  }
  return en ? L"Connecting…" : L"正在连接…";
}

constexpr float sshStageProgressRatio(exec::ssh::SshConnectStage stage) noexcept {
  using S = exec::ssh::SshConnectStage;
  switch (stage) {
    case S::Resolve: return 0.14f;
    case S::Connect: return 0.30f;
    case S::Handshake: return 0.48f;
    case S::Auth: return 0.66f;
    case S::Sftp: return 0.84f;
    case S::Ready: return 0.96f;
  }
  return 0.14f;
}

std::wstring sshLocalizedFailureHeading(std::wstring_view code, bool en) {
  if (code == L"SSH_CANCELLED" || code == L"SSH_HANDSHAKE_CANCELLED" || code == L"SSH_SFTP_CANCELLED") {
    return en ? L"Connection cancelled" : L"连接已取消";
  }
  if (code == L"SSH_AUTH_FAILED" || code == L"SSH_AUTH_CANCELLED") {
    return en ? L"Authentication failed — check username, key file, or password"
              : L"身份认证失败，请检查用户名、私钥或口令";
  }
  if (code == L"SSH_HOST_KEY_MISMATCH" || code == L"SSH_HOST_KEY_REJECTED") {
    return en ? L"Host key verification failed" : L"主机密钥核验未通过";
  }
  if (code == L"SSH_HANDSHAKE_FAILED") {
    return en ? L"SSH handshake failed — check port and server status"
              : L"SSH 握手失败，请检查端口与远端 SSH 服务状态";
  }
  if (code == L"SSH_SFTP_INIT_FAILED") {
    return en ? L"SFTP subsystem could not be started on the remote host"
              : L"远端主机未能启动 SFTP 子系统";
  }
  if (code == L"SSH_PROXYJUMP_LOOP") {
    return en ? L"ProxyJump chain exceeded maximum depth" : L"ProxyJump 跳板链深度超限";
  }
  return en ? L"Could not connect to remote host" : L"无法连接到远程主机";
}

// 渲染可滚动的等宽诊断日志代码卡片（含一键复制按钮；最多展示 200 行）
void renderSshDiagnosticLogCard(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal) {
  const auto& logs = ctrl->sshModalLogs();
  if (logs.empty()) return;

  // 独立 Key 包裹内部 UseMemo/UseState，防止日志空/非空切换时改变父级钩子数量
  el::ui::Key(0x5353484Du, [&]() {
  auto copied_st = el::ui::UseState(false);
  auto copied_gen = el::ui::UseState<uint64_t>(0u);
  const el::Color card_bg = ctrl->isDarkTheme() ? pal.bg_canvas : pal.bg_subtle;
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .growWeight(1.f)
          .minSize(0.f, 110.f)
          .background(card_bg)
          .border(pal.border_hairline, 1.f)
          .radius(8.f)
          .clipContent(),
      [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(30.f)
                .padding(10.f, 0.f, 6.f, 0.f)
                .background(pal.bg_module_platform)
                .alignItems(el::Align::Center),
            [&]() {
              el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
              hf.size = 11.5f;
              hf.weight = 500;
              el::ui::TextProps htp{ctrl->tr(L"连接诊断日志", L"Diagnostic log"),
                                    el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              htp.fontSpec = &hf;
              el::ui::Text(htp, el::Mod().growWeight(1.f));

              const bool is_copied = copied_st.get();
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(22.f).padding(8.f, 0.f).gapSize(4.f)
                      .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  el::ui::makeActivatableHandler([ctrl, copied_st, copied_gen]() mutable {
                    ctrl->copySshModalLogs();
                    const uint64_t next_gen = copied_gen.peek() + 1u;
                    copied_gen.mutate() = next_gen;
                    copied_st.set(true);
                    el::postDelayed(1.5, [copied_st, copied_gen, next_gen]() mutable {
                      if (copied_st.valid() && copied_gen.valid() && copied_gen.peek() == next_gen) {
                        copied_st.set(false);
                      }
                    });
                  }),
                  [&]() {
                    renderVecIcon(is_copied ? L"check" : L"copy", 12.f,
                                  is_copied ? pal.success : pal.text_secondary);
                    el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                    cf.size = 11.5f;
                    el::ui::TextProps ctp{
                        is_copied ? ctrl->tr(L"已复制", L"Copied") : ctrl->tr(L"复制", L"Copy"),
                        el::Tk::kFontBase,
                        is_copied ? el::Tk::kColorSuccess : el::Tk::kColorTextSecondary};
                    ctp.fontSpec = &cf;
                    el::ui::Text(ctp);
                  },
                  pal.bg_active, true);
            });

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));

        // 依赖单调日志序号触发自动滚动，满 200 行环形淘汰后依然持续跟随最新日志
        auto log_scroll = el::ui::UseMemo<std::shared_ptr<el::NodeRef>>(
            0x5353484Cu, []() { return std::make_shared<el::NodeRef>(); });
        auto last_log_seq = el::ui::UseState<uint64_t>(0u);
        *log_scroll = el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f).padding(8.f, 6.f), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(3.f), [&]() {
            el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
            mf.size = 11.5f;
            mf.lineHeight = 16.f;
            for (const auto& entry : logs) {
              const el::TokenId col =
                  (entry.level == exec::ssh::SshProgressLogLevel::Error)
                      ? el::Tk::kColorDanger
                      : ((entry.level == exec::ssh::SshProgressLogLevel::Warn)
                             ? el::Tk::kColorWarning
                             : el::Tk::kColorTextSecondary);
              std::wstring line = entry.text;
              if (entry.level == exec::ssh::SshProgressLogLevel::Warn) line = L"[WARN] " + line;
              else if (entry.level == exec::ssh::SshProgressLogLevel::Error) line = L"[ERROR] " + line;
              el::ui::TextProps ltp{line, el::Tk::kFontMono, col};
              ltp.fontSpec = &mf;
              ltp.wrap = true;
              el::ui::Text(ltp, el::Mod().fillMaxWidth());
            }
          });
        });
        const uint64_t cur_seq = ctrl->sshModalLogSeq();
        if (cur_seq != last_log_seq.peek()) {
          last_log_seq.mutate() = cur_seq;
          el::postDelayed(0.0, [log_scroll]() {
            if (log_scroll && log_scroll->valid()) {
              el::setScrollOffset(*log_scroll, 1e9f);
            }
          });
        }
      });
  });
}

}  // namespace

void renderSshWorkspaceModal(const std::shared_ptr<AppController>& ctrl) {
  // 独立 Key 隔离模态框动态展开的子控件 hook 槽位，避免开关时挤移 renderAuxModals 下游状态槽
  el::ui::Key(0x53534857ULL, [&]() {
  const bool open = ctrl->isSshWorkspaceModalOpen();
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());

  auto path_draft = el::ui::UseState(std::wstring{});
  auto synced_dir = el::ui::UseState(std::wstring{});
  auto cached_hosts = el::ui::UseState(std::vector<compat::SshHostProfile>{});
  if (open && ctrl->sshModalCurrentDir() != synced_dir.peek()) {
    synced_dir.mutate() = ctrl->sshModalCurrentDir();
    path_draft.mutate() = ctrl->sshModalCurrentDir();
  }
  // 打开时刷新主机列表，关闭退场动画期间沿用缓存快照，待 onClosed 卸载后再清空（避免首帧塌陷）
  if (open) {
    cached_hosts.mutate() = ctrl->listSshHosts();
  }
  const std::vector<compat::SshHostProfile>& hosts = cached_hosts.peek();

  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"连接远程 SSH 工作区", L"Open Remote SSH Workspace");
  dp.width = 560.f;
  dp.titleWeight = 500;
  dp.onClose = [ctrl]() { ctrl->closeSshWorkspaceModal(); };
  dp.onClosed = [ctrl, close_gen = ctrl->sshModalReqGen(), cached_hosts, synced_dir, path_draft]() mutable {
    ctrl->finalizeSshWorkspaceModalClosed(close_gen);
    if (ctrl->sshModalReqGen() == close_gen && !ctrl->isSshWorkspaceModalOpen()) {
      if (cached_hosts.valid()) cached_hosts.mutate().clear();
      if (synced_dir.valid()) synced_dir.mutate().clear();
      if (path_draft.valid()) path_draft.mutate().clear();
    }
  };

  el::ui::Dialog(
      dp,
      [&]() {
        if (hosts.empty()) {
          el::ui::Key(0x53534845ULL, [&]() {
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .padding(8.f, 12.f)
                    .gapSize(12.f)
                    .alignItems(el::Align::Start),
                [&]() {
                  el::ui::TextProps tp{
                      ctrl->tr(L"尚未发现任何已配置的 SSH 远程主机。请先添加服务器连接参数，或从 ~/.ssh/config 一键导入。",
                               L"No SSH remote hosts configured yet. Add a server profile or sync from ~/.ssh/config first."),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  el::ui::Text(tp, el::Mod().fillMaxWidth());

                  renderPrimaryActionBtn(
                      pal, ctrl->tr(L"前往管理 SSH 主机…", L"Manage SSH Hosts…"), false,
                      [ctrl]() {
                        ctrl->closeSshWorkspaceModal();
                        ctrl->openSettings(SettingsSection::Ssh);
                      });
                });
          });
          return;
        }

        el::ui::Key(0x53534842ULL, [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          // 1) 主机选择行 + 管理入口
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            std::vector<el::ui::SelectOption> host_opts;
            host_opts.reserve(hosts.size());
            for (const auto& h : hosts) {
              std::string label_u8 = h.title.empty() ? h.id : (h.title + " (" + h.id + ")");
              if (!h.host.empty()) {
                label_u8 += " — " + (h.user.empty() ? "" : (h.user + "@")) + h.host;
              }
              host_opts.push_back({utf::utf8ToWide(label_u8), utf::utf8ToWide(h.id)});
            }

            el::ui::SelectProps sp;
            sp.value = utf::utf8ToWide(ctrl->sshModalSelectedHostId());
            sp.size = el::ControlSize::Sm;
            sp.options = &host_opts;
            sp.onChange = [ctrl](std::wstring v) {
              ctrl->selectSshModalHost(utf::wideToUtf8(v));
            };
            el::ui::Select(sp, el::Mod().growWeight(1.f));

            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"管理主机…", L"Manage…"), true, false,
                [ctrl]() {
                  ctrl->closeSshWorkspaceModal();
                  ctrl->openSettings(SettingsSection::Ssh);
                });
          });

          // 2) 远端 POSIX 路径输入与上级/刷新操作
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            const bool modal_loading = ctrl->isSshModalLoading();
            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"上级", L"Up"), true,
                modal_loading || ctrl->sshModalCurrentDir() == L"/",
                [ctrl]() { ctrl->navigateSshModalParent(); });

            el::ui::InputProps pi;
            pi.value = path_draft.get();
            pi.placeholder = L"/home/ubuntu/project";
            pi.size = el::ControlSize::Sm;
            pi.disabled = modal_loading;
            pi.onChange = [path_draft](std::wstring v) mutable { path_draft.set(std::move(v)); };
            pi.onKeyDown = [ctrl, path_draft](el::Event& ev) -> bool {
              if (ev.vk == el::Key::kEnter && !ev.repeat && !ctrl->isSshModalLoading()) {
                ctrl->navigateSshModalDir(path_draft.peek());
                return true;
              }
              return false;
            };
            el::ui::Input(pi, el::Mod().growWeight(1.f));

            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"前往", L"Go"), true, modal_loading,
                [ctrl, path_draft]() { ctrl->navigateSshModalDir(path_draft.peek()); });
          });

          // 3) SFTP 远端目录树列表 / 连接阶段进度与诊断日志卡片
          el::ui::Column(
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(316.f)
                  .background(pal.bg_surface)
                  .border(pal.border_card, 1.f)
                  .radius(12.f)
                  .clipContent(),
              [&]() {
                if (ctrl->isSshModalLoading()) {
                  if (ctrl->isSshModalConnecting() && ctrl->shouldShowSshModalProgress()) {
                    el::ui::Key(0x53534801u, [&]() {
                      const auto st = ctrl->sshModalConnectStage();
                      const float ratio = sshStageProgressRatio(st);
                      el::ui::Column(
                          el::Mod().fillMaxSize().padding(14.f).gapSize(10.f),
                          [&]() {
                            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                              renderStateDot(SessionDotState::Ongoing, pal.accent, 14.f);
                              el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                              sf.size = 13.f;
                              sf.weight = 500;
                              el::ui::TextProps stp{sshStageLabel(st, ctrl->isEnglish()),
                                                    el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                              stp.fontSpec = &sf;
                              el::ui::Text(stp, el::Mod().growWeight(1.f));

                              renderSecondaryOutlineBtn(
                                  pal, ctrl->tr(L"停止连接", L"Stop"), true, false,
                                  [ctrl]() { ctrl->cancelSshModalConnect(); });
                            });

                            // 按固定 6 阶段推进填充比例进度条
                            el::ui::PaintBoxProps pb;
                            pb.paint = [ratio, track = pal.bg_hover, fill = pal.accent](
                                           el::Canvas& cv, const el::Rect& r) {
                              const float rad = r.h * 0.5f;
                              cv.fillRoundRect(r, rad, track);
                              const float fw = std::max(r.h, r.w * std::clamp(ratio, 0.f, 1.f));
                              cv.fillRoundRect({r.x, r.y, std::min(r.w, fw), r.h}, rad, fill);
                            };
                            el::ui::PaintBox(pb, el::Mod().fillMaxWidth().fixedHeight(6.f));

                            renderSshDiagnosticLogCard(ctrl, pal);
                          });
                    });
                  } else {
                    el::ui::Key(0x53534802u, [&]() {
                      el::ui::Column(
                          el::Mod().fillMaxSize().padding(16.f).gapSize(10.f)
                              .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                          [&]() {
                            el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                              renderStateDot(SessionDotState::Ongoing, pal.accent, 14.f);
                              el::ui::TextProps lp{
                                  ctrl->tr(L"正在通过 SFTP 读取远端目录…", L"Reading remote directory via SFTP…"),
                                  el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                              el::ui::Text(lp);
                            });
                            renderSecondaryOutlineBtn(
                                pal, ctrl->tr(L"停止", L"Stop"), true, false,
                                [ctrl]() { ctrl->cancelSshModalConnect(); });
                          });
                    });
                  }
                  return;
                }

                if (!ctrl->sshModalError().empty()) {
                  el::ui::Key(0x53534803u, [&]() {
                    el::ui::Column(el::Mod().fillMaxSize().padding(14.f).gapSize(10.f), [&]() {
                      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        renderVecIcon(L"warning", 15.f, pal.danger);
                        el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                        hf.size = 13.f;
                        hf.weight = 600;
                        const std::wstring heading =
                            sshLocalizedFailureHeading(ctrl->sshModalErrorCode(), ctrl->isEnglish());
                        el::ui::TextProps htp{heading, el::Tk::kFontBase, el::Tk::kColorDanger};
                        htp.fontSpec = &hf;
                        htp.wrap = true;
                        el::ui::Text(htp, el::Mod().growWeight(1.f));

                        renderSecondaryOutlineBtn(
                            pal, ctrl->tr(L"重试", L"Retry"), true, false,
                            [ctrl]() { ctrl->retrySshModalConnect(); });
                      });

                      if (ctrl->sshModalLogs().empty()) {
                        el::ui::Key(0x53534831u, [&]() {
                          el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
                            el::ui::TextProps ep{ctrl->sshModalError(), el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                            ep.wrap = true;
                            el::ui::Text(ep, el::Mod().fillMaxWidth());
                          });
                        });
                      } else {
                        el::ui::Key(0x53534832u, [&]() {
                          el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().maxSize(9999.f, 52.f), [&]() {
                            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                            df.size = 12.f;
                            df.lineHeight = 17.f;
                            el::ui::TextProps ep{ctrl->sshModalError(), el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                            ep.fontSpec = &df;
                            ep.wrap = true;
                            el::ui::Text(ep, el::Mod().fillMaxWidth());
                          });
                          renderSshDiagnosticLogCard(ctrl, pal);
                        });
                      }
                    });
                  });
                  return;
                }

                const auto& entries = ctrl->sshModalEntries();
                if (entries.empty()) {
                  el::ui::Key(0x53534804u, [&]() {
                    el::ui::Box(
                        el::Mod().fillMaxSize().padding(16.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                        [&]() {
                          el::ui::TextProps ep{ctrl->tr(L"此目录为空", L"Directory is empty"),
                                               el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                          el::ui::Text(ep);
                        });
                  });
                  return;
                }

                el::ui::Key(0x53534805u, [&]() {
                  el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxSize().padding(6.f), [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                    for (const auto& item : entries) {
                      el::ui::Key(fnv1a64(item.full_path), [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .fillMaxWidth()
                                .fixedHeight(30.f)
                                .padding(10.f, 0.f)
                                .gapSize(8.f)
                                .alignItems(el::Align::Center)
                                .cursorShape(item.is_dir ? el::CursorShape::Hand : el::CursorShape::Arrow),
                            el::Color(0u),
                            item.is_dir ? pal.bg_hover : el::Color(0u),
                            8.f, el::Color(0u), 0.f,
                            [ctrl, is_dir = item.is_dir, fp = item.full_path](el::Event& ev) {
                              if (is_dir && ev.type == el::EventType::PointerDown && ev.button == 0) {
                                ctrl->navigateSshModalDir(fp);
                                return true;
                              }
                              return false;
                            },
                            [&]() {
                              if (item.is_dir) {
                                renderDshIcon(DshIcon::FolderClosed, 15.f, pal.accent);
                              } else {
                                renderFileTreeIcon(item.name, 14.5f);
                              }
                              el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
                              rf.size = 13.f;
                              rf.weight = item.is_dir ? 500 : 400;
                              el::ui::TextProps rtp{
                                  item.name, el::Tk::kFontBase,
                                  item.is_dir ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary};
                              rtp.fontSpec = &rf;
                              rtp.maxLines = 1;
                              rtp.ellipsis = true;
                              el::ui::Text(rtp, el::Mod().growWeight(1.f));
                            });
                      });
                    }
                  });
                });
                });
              });
        });
        });
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSshWorkspaceModal(); };
          el::ui::Button(cancel);

          if (!hosts.empty()) {
            el::ui::Key(0x5353484FULL, [&]() {
              el::ui::ButtonProps ok;
              ok.label = ctrl->tr(L"打开远程工作区", L"Open Remote Workspace");
              ok.type = el::ui::ButtonType::Primary;
              ok.disabled = ctrl->sshModalSelectedHostId().empty() ||
                            ctrl->isSshModalLoading() ||
                            ctrl->isSshModalConnecting() ||
                            !ctrl->sshModalError().empty();
              ok.onClick = [ctrl, path_draft]() {
                ctrl->confirmSshWorkspaceModal(path_draft.peek());
              };
              el::ui::Button(ok);
            });
          }
        });
      });
  });
}

}  // namespace dsh::ui
