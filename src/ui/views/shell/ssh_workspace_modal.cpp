#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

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

}  // namespace

void renderSshWorkspaceModal(const std::shared_ptr<AppController>& ctrl) {
  const bool open = ctrl->isSshWorkspaceModalOpen();
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  const auto hosts = ctrl->listSshHosts();

  auto path_draft = el::ui::UseState(std::wstring{});
  auto synced_dir = el::ui::UseState(std::wstring{});
  if (open && ctrl->sshModalCurrentDir() != synced_dir.peek()) {
    synced_dir.set(ctrl->sshModalCurrentDir());
    path_draft.set(ctrl->sshModalCurrentDir());
  } else if (!open && !synced_dir.peek().empty()) {
    // 关闭弹窗时清空已同步目录标记，确保下次打开重新同步当前路径
    synced_dir.set(std::wstring{});
  }

  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"连接远程 SSH 工作区", L"Open Remote SSH Workspace");
  dp.width = 560.f;
  dp.onClose = [ctrl]() { ctrl->closeSshWorkspaceModal(); };

  el::ui::Dialog(
      dp,
      [&]() {
        if (!open) return;

        if (hosts.empty()) {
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
          return;
        }

        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          // 1) 主机选择行 + 管理入口
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            static thread_local std::vector<el::ui::SelectOption> host_opts;
            host_opts.clear();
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
            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"上级", L"Up"), true,
                ctrl->isSshModalLoading() || ctrl->sshModalCurrentDir() == L"/",
                [ctrl]() { ctrl->navigateSshModalParent(); });

            el::ui::InputProps pi;
            pi.value = path_draft.get();
            pi.placeholder = L"/home/ubuntu/project";
            pi.size = el::ControlSize::Sm;
            pi.onChange = [path_draft](std::wstring v) mutable { path_draft.set(std::move(v)); };
            pi.onKeyDown = [ctrl, path_draft](el::Event& ev) -> bool {
              if (ev.vk == el::Key::kEnter) {
                ctrl->navigateSshModalDir(path_draft.peek());
                return true;
              }
              return false;
            };
            el::ui::Input(pi, el::Mod().growWeight(1.f));

            renderSecondaryOutlineBtn(
                pal, ctrl->tr(L"前往", L"Go"), true, ctrl->isSshModalLoading(),
                [ctrl, path_draft]() { ctrl->navigateSshModalDir(path_draft.peek()); });
          });

          // 3) SFTP 远端目录树列表
          el::ui::Column(
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(270.f)
                  .background(pal.bg_surface)
                  .border(pal.border_card, 1.f)
                  .radius(12.f)
                  .clipContent(),
              [&]() {
                if (ctrl->isSshModalLoading()) {
                  el::ui::Box(
                      el::Mod().fillMaxSize().padding(16.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      [&]() {
                        el::ui::TextProps lp{
                            ctrl->tr(L"正在通过 SFTP 读取远端目录…", L"Reading remote directory via SFTP…"),
                            el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        el::ui::Text(lp);
                      });
                  return;
                }

                if (!ctrl->sshModalError().empty()) {
                  el::ui::Box(el::Mod().fillMaxSize().padding(16.f), [&]() {
                    el::ui::TextProps ep{ctrl->sshModalError(), el::Tk::kFontBase, el::Tk::kColorDanger};
                    el::ui::Text(ep, el::Mod().fillMaxWidth());
                  });
                  return;
                }

                const auto& entries = ctrl->sshModalEntries();
                if (entries.empty()) {
                  el::ui::Box(
                      el::Mod().fillMaxSize().padding(16.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      [&]() {
                        el::ui::TextProps ep{ctrl->tr(L"此目录为空", L"Directory is empty"),
                                             el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                        el::ui::Text(ep);
                      });
                  return;
                }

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
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSshWorkspaceModal(); };
          el::ui::Button(cancel);

          if (!hosts.empty()) {
            el::ui::ButtonProps ok;
            ok.label = ctrl->tr(L"打开远程工作区", L"Open Remote Workspace");
            ok.type = el::ui::ButtonType::Primary;
            ok.disabled = ctrl->sshModalSelectedHostId().empty();
            ok.onClick = [ctrl, path_draft]() {
              ctrl->confirmSshWorkspaceModal(path_draft.peek());
            };
            el::ui::Button(ok);
          }
        });
      });
}

}  // namespace dsh::ui
