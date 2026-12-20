#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/plugins/plugin_form_primitives.h"
#include "ui/views/plugins/risk_confirm_modal.h"

#include <nlohmann/json.hpp>

#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>

namespace dsh::ui {
namespace {

bool isDshnPathW(std::wstring_view w) {
  if (w.size() < 5) return false;
  std::wstring ext(w.substr(w.size() - 5));
  for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
  return ext == L".dshn";
}

// 预读本地目录 plugin.json，检测是否声明原生可执行运行时（runtime.type == "native"）
bool isLocalDirNativePlugin(const std::filesystem::path& dir) {
  std::error_code ec;
  const auto manifest_path = dir / "plugin.json";
  if (!std::filesystem::is_regular_file(manifest_path, ec)) return false;
  std::ifstream ifs(manifest_path, std::ios::binary);
  if (!ifs.is_open()) return false;
  const auto j = nlohmann::json::parse(ifs, nullptr, false);
  if (!j.is_object() || !j.contains("runtime") || !j["runtime"].is_object()) return false;
  const auto& rt = j["runtime"];
  return rt.contains("type") && rt["type"].is_string() && rt["type"].get_ref<const std::string&>() == "native";
}

// 渲染 .dshn 安装包结构预检卡片（图标、版本、作者、平台兼容性与能力摘要）
void renderPackagePreviewCard(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const plugin::PackagePreviewInfo& info) {
  const auto& m = info.manifest;
  const bool en = ctrl->isEnglish();
  const std::wstring pname = utf::utf8ToWide(en ? m.name_en : m.name_zh);
  const std::wstring pdesc = utf::utf8ToWide(en ? m.desc_en : m.desc_zh);
  const std::wstring plat_w = utf::utf8ToWide(plugin::currentPlatformKey());

  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_card, 1.f).radius(10.f).padding(12.f).gapSize(8.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
          renderPluginArtworkTile(m.id, m.icon, pal, 42.f, 30.f, 9.f);
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
            el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
              renderPluginDetailText(pname, 14.f, 600, el::Tk::kColorTextPrimary);
              if (const std::wstring vt = formatPluginVersionBadge(m.version); !vt.empty()) {
                renderPluginStatusTag(vt, PluginTagTone::Neutral, pal);
              }
              renderPluginStatusTag(
                  (info.platform_supported ? (en ? L"Compatible: " : L"已适配 ") : (en ? L"Unsupported: " : L"不支持 ")) + plat_w,
                  info.platform_supported ? PluginTagTone::Success : PluginTagTone::Danger, pal);
            });
            std::wstring sub = utf::utf8ToWide(m.id);
            if (!m.author.empty()) sub += L" · " + utf::utf8ToWide(m.author);
            renderPluginDetailText(sub, 11.5f, 400, el::Tk::kColorTextPlaceholder, {}, true);
          });
        });

        if (!pdesc.empty()) {
          renderPluginDetailText(pdesc, 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
        }

        // 宿主版本 preflight 未通过：按 rc.4 原文说明并阻止安装
        // requirements 格式对齐 rc.4 presentation.ts：'<name> <range>' 以 ', ' 连接；无法给出具名要求时用 reasonIncompatibleVersionUnnamed
        if (!info.host_compatibility.compatible) {
          std::string requirements;
          if (info.host_compatibility.unmet.is_object()) {
            for (auto it = info.host_compatibility.unmet.begin(); it != info.host_compatibility.unmet.end(); ++it) {
              if (!requirements.empty()) requirements += ", ";
              requirements += it.key() + " " + (it.value().is_string() ? it.value().get<std::string>() : it.value().dump());
            }
          }
          std::wstring msg;
          if (requirements.empty()) {
            msg = utf::utf8ToWide(en
                ? "This plugin is incompatible with the running DSH version; running it may cause crashes or data loss."
                : "这个插件与当前 DSH 版本不兼容，运行它可能导致崩溃或数据丢失。");
          } else {
            msg = utf::utf8ToWide(en
                ? "{plugin} is incompatible with DSH {runtime} (requires {requirements}); running it may cause crashes or data loss."
                : "{plugin} 与 DSH {runtime} 不兼容（要求 {requirements}），运行它可能导致崩溃或数据丢失。");
            auto replaceToken = [&msg](const wchar_t* token, const std::wstring& value) {
              const std::wstring from(token);
              for (size_t pos = msg.find(from); pos != std::wstring::npos; pos = msg.find(from, pos + value.size())) {
                msg.replace(pos, from.size(), value);
              }
            };
            // rc.4：{plugin} 为 '<名>@<版本>'，{requirements} 为 '名字 范围' 列表
            replaceToken(L"{plugin}", utf::utf8ToWide((m.package_name.empty() ? m.id : m.package_name) + "@" + m.version));
            replaceToken(L"{runtime}", utf::utf8ToWide(std::string(plugin::hostRuntimeVersion())));
            replaceToken(L"{requirements}", utf::utf8ToWide(requirements));
          }
          el::ui::Box(el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(10.f, 8.f), [&]() {
            renderPluginDetailText(msg, 12.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
          });
        }
        // command/未知运行时：给出明确诊断，不当作等价插件运行时安装
        if (!info.runtime_diagnostic.empty()) {
          el::ui::Box(el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(10.f, 8.f), [&]() {
            renderPluginDetailText(utf::utf8ToWide(info.runtime_diagnostic), 12.f, 400, el::Tk::kColorDanger,
                                   el::Mod().fillMaxWidth());
          });
        }

        std::wstring caps;
        auto pushCap = [&](std::wstring_view text) {
          if (text.empty()) return;
          if (!caps.empty()) caps += L"  ·  ";
          caps.append(text);
        };
        if (!m.nav_pages.empty()) {
          pushCap(std::wstring(ctrl->tr(L"主页面", L"Pages")) + L" " + std::to_wstring(m.nav_pages.size()));
        }
        if (!m.dock_tabs.empty()) {
          pushCap(std::wstring(ctrl->tr(L"工作栏", L"Dock")) + L" " + std::to_wstring(m.dock_tabs.size()));
        }
        if (m.runtime.type == "native") pushCap(ctrl->tr(L"原生 C++ 插件", L"Native binary"));
        if (info.already_installed) {
          pushCap(std::wstring(ctrl->tr(L"覆盖升级已安装版本 ", L"Upgrades installed ")) +
                  utf::utf8ToWide(info.installed_version));
        }
        if (!caps.empty()) renderPluginDetailText(caps, 11.5f, 400, el::Tk::kColorTextSecondary, {}, true);
      });
}

}  // namespace

void renderPluginInstallModal(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<bool> open,
                              el::State<PluginViewRoute> route,
                              el::State<std::string> active_tab) {
  el::ui::Key(pluginFormKeyHash("plugin_install_modal"), [&]() {
    struct CachedPkgPreview {
      std::wstring path;
      bool valid = false;
      plugin::PackagePreviewInfo info;
      std::wstring error;
    };
    auto path_draft = el::ui::UseState(std::wstring{});
    auto enable_now = el::ui::UseState(true);
    auto guide_open = el::ui::UseState(false);
    auto err_text = el::ui::UseState(std::wstring{});
    auto pkg_cache = el::ui::UseState<CachedPkgPreview>(CachedPkgPreview{});
    auto native_risk_open = el::ui::UseState(false);

    if (!open.get() && native_risk_open.peek()) native_risk_open.mutate() = false;

    const std::wstring cur_trimmed = trimWideCopy(path_draft.get());
    const bool is_dshn = isDshnPathW(cur_trimmed);
    if (is_dshn && pkg_cache.peek().path != cur_trimmed) {
      CachedPkgPreview next;
      next.path = cur_trimmed;
      if (cur_trimmed.starts_with(L"\\\\") || cur_trimmed.starts_with(L"//")) {
        next.error = std::wstring(ctrl->tr(
            L"请先将 .dshn 插件包复制到本机磁盘后再安装。",
            L"Copy the .dshn package to a local disk before installing."));
      } else if (auto inspected = ctrl->inspectPluginPackage(std::filesystem::path(cur_trimmed)); inspected) {
        next.valid = true;
        next.info = std::move(inspected.value());
      } else {
        next.error = utf::utf8ToWide(inspected.error().message);
      }
      pkg_cache.mutate() = std::move(next);
    } else if (!is_dshn && !pkg_cache.peek().path.empty()) {
      pkg_cache.mutate() = CachedPkgPreview{};
    }

    const CachedPkgPreview& cur_pkg = pkg_cache.peek();
    const bool blocked_by_pkg = is_dshn && (!cur_pkg.valid || !cur_pkg.info.platform_supported ||
                                              !cur_pkg.info.host_compatibility.compatible ||
                                              !cur_pkg.info.runtime_diagnostic.empty());
    const bool install_busy = ctrl->isExternalPluginInstalling();

    // 实际触发异步安装流程（普通目录/非原生包直接进入，原生二进制 .dshn 经风险弹窗勾选确认后进入）
    auto runLocalInstall = [ctrl, open, path_draft, enable_now, err_text, active_tab, route]() mutable {
      const std::wstring raw = trimWideCopy(path_draft.peek());
      if (raw.empty()) return;
      err_text.set(L"");
      ctrl->installPluginFromPathAsync(
          std::filesystem::path(raw), enable_now.peek(),
          [ctrl, path_draft, err_text, open, active_tab, route](Result<std::string> res) mutable {
            if (!res) {
              if (err_text.valid()) err_text.set(utf::utf8ToWide(res.error().message));
              return;
            }
            if (auto conn = ctrl->connectorsController()) conn->clearActivationPrompt();
            if (path_draft.valid()) path_draft.set(L"");
            if (err_text.valid()) err_text.set(L"");
            if (open.valid()) open.set(false);
            if (active_tab.valid()) active_tab.set("installed");
            if (route.valid()) route.set({PluginViewRoute::Kind::PackageDetail, res.value(), false, {}, {}});
          });
    };

    auto submitInstall = [ctrl, open, path_draft, enable_now, err_text, pkg_cache,
                          native_risk_open, active_tab, route, blocked_by_pkg,
                          runLocalInstall]() mutable {
      if (blocked_by_pkg || ctrl->isExternalPluginInstalling()) return;
      const std::wstring raw = trimWideCopy(path_draft.peek());
      if (raw.empty()) return;
      const std::string trimmed_u8 = trimAsciiCopy(utf::wideToUtf8(raw));

      // 拦截 UNC 网络共享路径，避免在 UI 线程同步探测 SMB 超时冻结界面
      if (trimmed_u8.starts_with("\\\\") || trimmed_u8.starts_with("//")) {
        err_text.set(std::wstring(ctrl->tr(
            L"为避免网络共享阻塞，请先将扩展包复制到本机磁盘后再安装。",
            L"UNC network paths are not supported directly. Copy the package to a local disk first.")));
        return;
      }

      const std::string official_id = UiPluginHost::resolveOfficialPluginId(ctrl->pluginManager(), trimmed_u8);
      const std::filesystem::path fs_path(raw);
      std::error_code ec;
      const bool is_local_target =
          std::filesystem::exists(fs_path / "plugin.json", ec) || std::filesystem::is_regular_file(fs_path, ec);
      if (!official_id.empty() && !is_local_target) {
        if (auto info = ctrl->pluginManager().getPluginInfo(official_id);
            info && info->manifest.source == plugin::PluginSource::Builtin && !info->manifest.hidden_from_manager) {
          path_draft.set(L"");
          err_text.set(L"");
          open.set(false);
          const auto conn = ctrl->connectorsController();
          if (info->manifest.official_connector && !info->installed) {
            // 命中未安装官方连接器：立即关闭普通添加弹窗并拉起四阶段即时安装向导
            if (conn) conn->startOfficialConnectorInstall(official_id);
            return;
          }
          if (enable_now.peek()) {
            if (info->manifest.official_connector) {
              if (conn) conn->setOfficialConnectorEnabledAsync(official_id, true, /*trigger_activation=*/false);
            } else {
              ctrl->setPluginEnabledUi(official_id, true);
            }
          }
          if (conn) conn->clearActivationPrompt();
          active_tab.set("installed");
          route.set({PluginViewRoute::Kind::PackageDetail, official_id, false, {}, {}});
          return;
        }
      }

      // 外部 .dshn 与本地目录原生可执行二进制插件统一先弹出风险勾选确认
      if (isDshnPathW(raw)) {
        CachedPkgPreview cached = pkg_cache.peek();
        if (cached.path != raw) {
          CachedPkgPreview fresh;
          fresh.path = raw;
          if (auto inspected = ctrl->inspectPluginPackage(fs_path); inspected) {
            fresh.valid = true;
            fresh.info = std::move(inspected.value());
          } else {
            fresh.error = utf::utf8ToWide(inspected.error().message);
          }
          pkg_cache.set(fresh);
          cached = std::move(fresh);
        }
        if (!cached.valid || !cached.info.platform_supported || !cached.info.host_compatibility.compatible ||
            !cached.info.runtime_diagnostic.empty()) {
          return;
        }
        if (cached.info.manifest.runtime.type == "native") {
          native_risk_open.set(true);
          return;
        }
      } else if (isLocalDirNativePlugin(fs_path)) {
        native_risk_open.set(true);
        return;
      }

      runLocalInstall();
    };

    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"安装第三方插件", L"Install a third-party plugin");
    dp.width = 560.f;
    dp.onClose = [open, err_text, native_risk_open]() mutable {
      native_risk_open.set(false);
      err_text.set(L"");
      open.set(false);
    };

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            renderPluginDetailText(
                ctrl->tr(L"选择 .dshn 插件安装包或本地扩展包目录，也可填写官方插件标识 / @deepseek-ai/... 包名直接启用。",
                         L"Select a .dshn plugin package or local bundle folder, or enter an official plugin ID / @deepseek-ai/... package name."),
                13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());

            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              el::ui::InputProps in;
              in.value = path_draft.get();
              in.placeholder = ctrl->tr(L".dshn 安装包路径、本地目录路径或官方插件 ID",
                                        L".dshn package path, local folder path, or official plugin ID");
              in.invalid = !err_text.get().empty() || (is_dshn && !cur_pkg.valid);
              in.size = el::ControlSize::Sm;
              in.onChange = [path_draft, err_text, native_risk_open](std::wstring v) mutable {
                path_draft.set(std::move(v));
                err_text.set(L"");
                native_risk_open.set(false);
              };
              in.onSubmit = submitInstall;
              el::ui::Input(in, el::Mod().growWeight(1.f));

              emitPluginDetailBtn(
                  ctrl->tr(L"选择 .dshn…", L"Select .dshn…"),
                  [ctrl, path_draft, err_text, native_risk_open]() mutable {
                    if (const std::wstring chosen = ctrl->pickPackageFileForPluginInstall(); !chosen.empty()) {
                      path_draft.set(chosen);
                      err_text.set(L"");
                      native_risk_open.set(false);
                    }
                  },
                  el::ui::ButtonType::Primary, el::ControlSize::Sm, install_busy);

              emitPluginDetailBtn(
                  ctrl->tr(L"选择目录…", L"Folder…"),
                  [ctrl, path_draft, err_text, native_risk_open]() mutable {
                    if (const std::wstring chosen = ctrl->pickDirectoryForPluginInstall(); !chosen.empty()) {
                      path_draft.set(chosen);
                      err_text.set(L"");
                      native_risk_open.set(false);
                    }
                  },
                  el::ui::ButtonType::Default, el::ControlSize::Sm, install_busy);
            });

            if (is_dshn) {
              el::ui::Key(pluginFormKeyHash("install_modal:pkg_preview"), [&]() {
                if (cur_pkg.valid) {
                  renderPackagePreviewCard(ctrl, pal, cur_pkg.info);
                } else if (!cur_pkg.error.empty()) {
                  el::ui::Box(el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(10.f, 8.f), [&]() {
                    renderPluginDetailText(cur_pkg.error, 12.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
                  });
                }
              });
            }

            if (const std::wstring cur_err = err_text.get(); !cur_err.empty()) {
              renderPluginDetailText(cur_err, 12.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
            }

            el::ui::CheckboxProps cb;
            cb.checked = enable_now.get();
            cb.label = ctrl->tr(L"安装完成后立即启用", L"Enable immediately after install");
            cb.onChange = [enable_now](bool v) mutable { enable_now.set(v); };
            el::ui::Checkbox(cb);

            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().padding(4.f, 3.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                [guide_open](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    guide_open.set(!guide_open.peek());
                    return true;
                  }
                  return false;
                },
                [&]() {
                  renderAnimatedChevron(guide_open.get(), 12.f, pal.text_secondary);
                  renderPluginDetailText(guide_open.get() ? ctrl->tr(L"收起引导", L"Hide guide")
                                                          : ctrl->tr(L"插件安装引导和示例", L"Plugin guide & examples"),
                                         12.5f, 400, el::Tk::kColorTextSecondary);
                });

            if (guide_open.get()) {
              el::ui::Key(pluginFormKeyHash("install_modal:guide"), [&]() {
                el::ui::Column(
                    el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f).padding(12.f, 10.f).gapSize(6.f),
                    [&]() {
                      renderPluginDetailText(
                          ctrl->tr(L"• .dshn 安装包（推荐）：由 dsh_cli --plugins pack 打包的零依赖 ZIP 安装包，支持原生可执行程序（runtime.type=\"native\"）、WebView 主页面/侧栏、MCP 工具、技能与命令，安装或升级时自动保留配置与数据。\n• 本地扩展包目录：包含 plugin.json 的目录，安装后复制至 $DSH_HOME/plugins/<id>。\n• 官方按需或隐藏插件：可直接输入插件 ID 或包名，例如 subagent-claude-code、subagent-codex、@deepseek-ai/dsh-experimental-ralph-bundle。",
                                   L"• .dshn package (recommended): self-contained ZIP archive built with dsh_cli --plugins pack, supporting native binaries (runtime.type=\"native\"), WebView pages/dock tabs, MCP tools, skills, and commands.\n• Local bundle folder: directory containing plugin.json, copied to $DSH_HOME/plugins/<id>.\n• Official plugins: enter an ID or package name such as subagent-claude-code, subagent-codex, or @deepseek-ai/dsh-experimental-ralph-bundle."),
                          12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
                      el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                        for (const wchar_t* sample : {L"subagent-claude-code", L"subagent-codex", L"@deepseek-ai/dsh-experimental-ralph-bundle"}) {
                          const std::wstring sample_w(sample);
                          el::ui::Key(pluginFormKeyHash("inst_sample:" + utf::wideToUtf8(sample_w)), [&]() {
                            emitPluginDetailBtn(sample_w, [path_draft, err_text, sample_w]() mutable {
                              path_draft.set(sample_w);
                              err_text.set(L"");
                            }, el::ui::ButtonType::Default, el::ControlSize::Sm);
                          });
                        }
                      });
                    });
              });
            }

            el::ui::Row(
                el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f).padding(10.f, 8.f).gapSize(8.f).alignItems(el::Align::Start),
                [&]() {
                  renderDshIcon(DshIcon::InfoCircle, 14.f, pal.warning);
                  renderPluginDetailText(
                      ctrl->tr(L"请确认插件来源可信。插件在本机以你的权限运行，来源不明的插件可能损坏 DeepSeek Harness 或泄露你的数据。",
                               L"Verify the plugin source. Plugins run locally with your permissions and untrusted plugins can access your data."),
                      11.5f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
                });
          });
        },
        open.get(),
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            emitPluginDetailBtn(ctrl->tr(L"取消", L"Cancel"), [open, err_text, native_risk_open]() mutable {
              native_risk_open.set(false);
              err_text.set(L"");
              open.set(false);
            });
            emitPluginDetailBtn(install_busy ? ctrl->tr(L"安装中…", L"Installing…") : ctrl->tr(L"安装", L"Install"),
                                submitInstall, el::ui::ButtonType::Primary, el::ControlSize::Md,
                                cur_trimmed.empty() || blocked_by_pkg || install_busy);
          });
        });

    // 原生二进制 .dshn 二次风险勾选确认弹窗
    RiskConfirmModalProps rcp;
    rcp.open = open.get() && native_risk_open.get();
    rcp.busy = install_busy;
    rcp.title = std::wstring(ctrl->tr(L"安装原生二进制插件？", L"Install native binary plugin?"));
    rcp.body = std::wstring(ctrl->tr(
        L"该插件包含本地可执行原生二进制程序，将以当前用户权限运行，可能访问或修改本机文件与敏感数据。请仅在确认来源完全可信时继续安装。",
        L"This plugin contains a local executable native binary that will run with your current user permissions and can access or modify local files and data. Continue only if you fully trust its source."));
    rcp.acknowledge_label = std::wstring(ctrl->tr(
        L"我已了解上述风险，并确认信任该原生插件来源",
        L"I understand the risks and trust this native plugin's source"));
    rcp.cancel_label = std::wstring(ctrl->tr(L"取消", L"Cancel"));
    rcp.confirm_label = std::wstring(ctrl->tr(L"确认安装", L"Confirm install"));
    rcp.on_cancel = [native_risk_open]() mutable { native_risk_open.set(false); };
    rcp.on_confirm = [native_risk_open, runLocalInstall]() mutable {
      native_risk_open.set(false);
      runLocalInstall();
    };
    renderRiskConfirmModal(rcp, pal);
  });
}

void renderPluginUninstallModal(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::State<std::string> confirm_uninstall_id,
                                el::State<PluginViewRoute> route) {
  (void)pal;
  el::ui::Key(pluginFormKeyHash("plugin_uninstall_modal"), [&]() {
    auto purge_data = el::ui::UseState(false);
    auto was_open = el::ui::UseState(false);
    auto cached_name = el::ui::UseState(std::wstring{});
    const std::string pid = confirm_uninstall_id.get();
    const bool open = !pid.empty();
    if (open && !was_open.peek()) {
      was_open.mutate() = true;
      purge_data.mutate() = false;
    } else if (!open && was_open.peek()) {
      was_open.mutate() = false;
    }
    if (open) {
      std::wstring display_name = utf::utf8ToWide(pid);
      if (auto info = ctrl->pluginManager().getPluginInfo(pid)) {
        display_name = utf::utf8ToWide(ctrl->isEnglish() ? info->manifest.name_en : info->manifest.name_zh);
      }
      if (cached_name.peek() != display_name) cached_name.mutate() = std::move(display_name);
    }

    const std::wstring& shown_name = cached_name.peek();
    const std::wstring dlg_title =
        shown_name.empty()
            ? std::wstring{}
            : (ctrl->isEnglish() ? (L"Uninstall \"" + shown_name + L"\"?") : (L"卸载「" + shown_name + L"」？"));
    auto closeModal = [confirm_uninstall_id, open]() mutable {
      if (!open) return;
      confirm_uninstall_id.set(std::string{});
    };
    el::ui::DialogProps dp;
    dp.title = dlg_title;
    dp.width = 430.f;
    dp.onClose = [confirm_uninstall_id]() mutable { confirm_uninstall_id.set(std::string{}); };

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            renderPluginDetailText(ctrl->tr(L"卸载后它提供的功能会消失。", L"What it provides goes away once it is uninstalled."),
                                   13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
            el::ui::CheckboxProps cb;
            cb.checked = purge_data.get();
            cb.label = ctrl->tr(L"同时删除插件本地数据（$DSH_HOME/plugin-data）",
                                L"Also delete plugin local data ($DSH_HOME/plugin-data)");
            cb.onChange = [purge_data, open](bool v) mutable {
              if (!open) return;
              purge_data.set(v);
            };
            el::ui::Checkbox(cb);
          });
        },
        open,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            emitPluginDetailBtn(ctrl->tr(L"取消", L"Cancel"), closeModal);
            emitPluginDetailBtn(
                ctrl->tr(L"卸载", L"Uninstall"),
                [ctrl, confirm_uninstall_id, purge_data, route, pid, open]() mutable {
                  if (!open) return;
                  const bool do_purge = purge_data.peek();
                  confirm_uninstall_id.set(std::string{});
                  ctrl->uninstallExternalPluginUi(pid, do_purge);
                  route.set({PluginViewRoute::Kind::List, {}, false, {}, {}});
                },
                el::ui::ButtonType::Danger);
          });
        });
  });
}

}  // namespace dsh::ui
