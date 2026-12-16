#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "plugin/services/forge_service.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/plugins/plugin_form_primitives.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

struct ForgeHostDraft {
  std::string sig;
  std::vector<std::string> hosts;
  std::wstring add_input;
  std::wstring add_error;
  std::unordered_set<std::string> reset_keys;
};

std::string lowerAsciiStr(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

// 校验并规范化纯主机名（可选 :port，禁止 scheme/路径/空格，自动转小写）
bool normalizeAndValidateForgeHost(std::string_view raw, std::string& out_host) {
  const std::string s = lowerAsciiStr(trimAsciiCopy(raw));
  if (s.empty() || s.size() > 255) return false;
  for (unsigned char c : s) {
    if (std::isspace(c) || c == '/' || c == '\\' || c == '?' || c == '#' || c == '@') return false;
  }

  std::string_view host_part = s;
  const size_t colon = s.find(':');
  if (colon != std::string::npos) {
    // 禁止多个冒号（非纯主机名:端口）
    if (s.find(':', colon + 1) != std::string::npos) return false;
    host_part = std::string_view(s).substr(0, colon);
    const std::string_view port_part = std::string_view(s).substr(colon + 1);
    if (port_part.empty() || port_part.size() > 5) return false;
    for (unsigned char c : port_part) {
      if (!std::isdigit(c)) return false;
    }
    int port_val = 0;
    auto [ptr, ec] = std::from_chars(port_part.data(), port_part.data() + port_part.size(), port_val);
    if (ec != std::errc{} || ptr != port_part.data() + port_part.size() || port_val < 1 || port_val > 65535) {
      return false;
    }
  }

  if (host_part.empty() || host_part.front() == '.' || host_part.back() == '.') return false;
  size_t pos = 0;
  while (pos < host_part.size()) {
    const size_t dot = host_part.find('.', pos);
    const std::string_view label =
        (dot == std::string_view::npos) ? host_part.substr(pos) : host_part.substr(pos, dot - pos);
    if (label.empty() || label.size() > 63) return false;
    auto isAlnum = [](unsigned char c) { return std::isalnum(c) != 0; };
    if (!isAlnum(static_cast<unsigned char>(label.front())) ||
        !isAlnum(static_cast<unsigned char>(label.back()))) {
      return false;
    }
    for (unsigned char c : label) {
      if (!isAlnum(c) && c != '-') return false;
    }
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }

  out_host = s;
  return true;
}

std::vector<std::string> loadConfiguredHosts(const nlohmann::json& cfg,
                                             const char* key,
                                             std::string_view default_host) {
  std::vector<std::string> out;
  for (const auto& item : readPluginJsonStringArray(cfg, key)) {
    const std::string h = lowerAsciiStr(item);
    if (!h.empty() && std::find(out.begin(), out.end(), h) == out.end()) {
      out.push_back(h);
    }
  }
  if (out.empty()) out.emplace_back(default_host);
  return out;
}

std::string defaultLoginCommand(bool is_github, const std::string& host) {
  if (is_github) {
    return (host == "github.com") ? "gh auth login" : ("gh auth login --hostname " + host);
  }
  return (host == "gitlab.com") ? "glab auth login" : ("glab auth login --hostname " + host);
}

// 渲染单个主机行（主机名、自动发现标识、实时 CLI 认证态、未登录复制命令与删除操作）
void renderForgeHostRow(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        bool is_github,
                        const std::string& host,
                        bool is_saved,
                        bool is_auto,
                        bool removable,
                        const std::shared_ptr<plugin::ForgeService>& forge_svc,
                        std::function<void()> on_remove) {
  const bool en = ctrl->isEnglish();
  const std::string platform = is_github ? "github" : "gitlab";
  const plugin::ForgeHostProbeResult probe =
      (is_saved && forge_svc) ? forge_svc->hostProbeSnapshot(platform, host) : plugin::ForgeHostProbeResult{};

  const bool show_probe = is_saved && forge_svc != nullptr;
  const bool is_probing = show_probe && (probe.probing || probe.host.empty());
  const bool is_authed = show_probe && !is_probing && probe.authenticated;
  const bool cli_missing = show_probe && !is_probing && !probe.authenticated && !probe.cli_installed;
  const bool unauthed = show_probe && !is_probing && !probe.authenticated && probe.cli_installed;

  const std::string login_cmd =
      unauthed ? (!probe.login_command.empty() ? probe.login_command : defaultLoginCommand(is_github, host))
               : std::string{};

  el::ui::Key(pluginFormKeyHash("forge_host_row:" + platform + ":" + host + (is_auto ? ":auto" : "")), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 10.f).gapSize(6.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
        el::ui::Row(el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
          renderPluginFormText(utf::utf8ToWide(host), 13.5f, 500, el::Tk::kColorTextPrimary, {}, true, true, true);
          if (is_auto) {
            renderPluginStatusTag(ctrl->tr(L"自动发现", L"Auto-discovered"), PluginTagTone::Info, pal);
          }
        });

        // 右侧认证状态指示
        if (!is_saved) {
          renderPluginStatusTag(ctrl->tr(L"未保存", L"Not saved"), PluginTagTone::Outline, pal);
        } else if (!forge_svc) {
          el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderStateDot(SessionDotState::Idle, pal.text_muted, 10.f);
            renderPluginFormText(ctrl->tr(L"插件未运行", L"Not running"), 12.f, 400, el::Tk::kColorTextSecondary);
          });
        } else if (is_probing) {
          el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderStateDot(SessionDotState::Ongoing, pal.accent, 12.f);
            renderPluginFormText(ctrl->tr(L"检测中…", L"Checking…"), 12.f, 400, el::Tk::kColorTextSecondary);
          });
        } else if (is_authed) {
          el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderStateDot(SessionDotState::Done, pal.success, 10.f);
            std::wstring lbl(ctrl->tr(L"已认证", L"Signed in"));
            if (!probe.account.empty()) lbl += L" · " + utf::utf8ToWide(probe.account);
            renderPluginFormText(lbl, 12.f, 400, el::Tk::kColorTextSecondary);
          });
        } else if (cli_missing) {
          el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderStateDot(SessionDotState::Error, pal.danger, 10.f);
            renderPluginFormText(ctrl->tr(L"CLI 未安装", L"CLI not installed"), 12.f, 400, el::Tk::kColorDanger);
          });
        } else {
          el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderStateDot(SessionDotState::Warning, pal.warning, 10.f);
            renderPluginFormText(ctrl->tr(L"未登录", L"Not signed in"), 12.f, 400, warnLabelToken());
          });
        }

        // 删除按钮（自动发现行与仅剩最后一台主机时禁用并提示原因）
        const std::wstring tip =
            removable
                ? (en ? (L"Remove " + utf::utf8ToWide(host)) : (L"移除 " + utf::utf8ToWide(host)))
                : (is_auto
                       ? std::wstring(ctrl->tr(L"已通过 glab 登录自动发现，在终端退出登录后会自动移除",
                                               L"Auto-discovered from glab sign-in; sign out in terminal to remove"))
                       : std::wstring(ctrl->tr(L"至少保留一个主机", L"Keep at least one host")));

        renderDshTooltip(tip, el::Placement::BelowCenter, [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fixedWidth(28.f)
                  .fixedHeight(28.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center)
                  .opacity(removable ? 1.f : 0.38f)
                  .cursorShape(removable ? el::CursorShape::Hand : el::CursorShape::NotAllowed),
              el::Color(0u), removable ? pal.hover_danger : el::Color(0u), 6.f, el::Color(0u), 0.f,
              removable ? el::ui::makeActivatableHandler(std::move(on_remove)) : el::EventFn{},
              [&]() { renderDshIcon(DshIcon::Trash, 14.f, removable ? pal.text_secondary : pal.text_muted); },
              el::Color(0u), removable, !removable);
        }, {}, 300);
      });

      // 未登录时展示登录命令与一键复制按钮
      if (unauthed && !login_cmd.empty()) {
        const std::wstring cmd_w = utf::utf8ToWide(login_cmd);
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .background(pal.bg_subtle)
                .border(pal.border_hairline, 1.f)
                .radius(8.f)
                .padding(10.f, 6.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center),
            [&]() {
              renderPluginFormText(cmd_w, 12.f, 400, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), true, false, true);
              renderCopyFeedbackIconBtn(
                  ctrl, cmd_w,
                  ctrl->tr(L"复制登录命令", L"Copy login command"),
                  ctrl->tr(L"已复制", L"Copied"),
                  26.f, 13.f, pal.text_secondary, pal.text_primary, pal.success);
            });
      }

      if (cli_missing) {
        const std::wstring msg_w =
            !probe.message.empty()
                ? utf::utf8ToWide(probe.message)
                : std::wstring(is_github
                                   ? ctrl->tr(L"未找到 gh 命令，请先安装 GitHub CLI 并登录。",
                                              L"gh CLI not found. Install GitHub CLI and sign in.")
                                   : ctrl->tr(L"未找到 glab 命令，请先安装 GitLab CLI 并登录。",
                                              L"glab CLI not found. Install GitLab CLI and sign in."));
        renderPluginFormText(msg_w, 12.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
      } else if (unauthed && !probe.message.empty()) {
        renderPluginFormText(utf::utf8ToWide(probe.message), 11.5f, 400, el::Tk::kColorTextPlaceholder,
                             el::Mod().fillMaxWidth());
      }
    });
  });
}

}  // namespace

void renderForgeHostConfigView(const std::shared_ptr<AppController>& ctrl,
                               const plugin::PluginRuntimeInfo& p,
                               std::string_view row_id,
                               const DshPalette& pal) {
  const bool is_github = (row_id == "forge-github");
  const bool en = ctrl->isEnglish();
  const std::string platform = is_github ? "github" : "gitlab";
  const char* self_key = is_github ? "github_hosts" : "gitlab_hosts";
  const char* other_key = is_github ? "gitlab_hosts" : "github_hosts";
  const std::string default_host = is_github ? "github.com" : "gitlab.com";
  const std::string other_default = is_github ? "gitlab.com" : "github.com";

  el::ui::Key(pluginFormKeyHash("forge_host_cfg:" + platform), [&]() {
    auto draft_st = el::ui::UseState(ForgeHostDraft{});
    const auto forge_svc = ctrl->pluginManager().services().get<plugin::ForgeService>();

    const std::vector<std::string> saved_hosts = loadConfiguredHosts(p.current_config, self_key, default_host);
    std::vector<std::string> other_hosts = loadConfiguredHosts(p.current_config, other_key, other_default);
    const std::vector<std::string> glab_admitted = forge_svc ? forge_svc->admittedGlabHosts() : std::vector<std::string>{};

    // GitHub 互斥集合同时纳入自动发现的已登录 GitLab 主机
    if (is_github) {
      for (const auto& ah : glab_admitted) {
        const std::string h = lowerAsciiStr(trimAsciiCopy(ah));
        if (!h.empty() && std::find(other_hosts.begin(), other_hosts.end(), h) == other_hosts.end()) {
          other_hosts.push_back(h);
        }
      }
    }

    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();
    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.hosts = saved_hosts;
      d.add_error.clear();
      d.reset_keys.clear();
    }

    const ForgeHostDraft snap = draft_st.get();

    // GitLab 页计算自动发现主机列表（过滤掉已配置或已暂存的同名主机）
    std::vector<std::string> auto_hosts;
    if (!is_github) {
      std::unordered_set<std::string> named(saved_hosts.begin(), saved_hosts.end());
      named.insert(snap.hosts.begin(), snap.hosts.end());
      for (const auto& ah : glab_admitted) {
        const std::string h = lowerAsciiStr(trimAsciiCopy(ah));
        if (!h.empty() && !named.contains(h) &&
            std::find(auto_hosts.begin(), auto_hosts.end(), h) == auto_hosts.end()) {
          auto_hosts.push_back(h);
        }
      }
    }

    // 汇总当前需探测的生效主机列表（已保存 + 自动发现）
    std::vector<std::string> listed_hosts = saved_hosts;
    listed_hosts.insert(listed_hosts.end(), auto_hosts.begin(), auto_hosts.end());
    std::string probe_sig = platform + "|";
    for (const auto& h : listed_hosts) {
      probe_sig += h;
      probe_sig.push_back('\n');
    }

    // 进入页面或生效主机列表变更（含保存后）自动发起 CLI 登录态探测
    el::ui::UseEffect(pluginFormKeyHash("forge_probe:" + probe_sig), [forge_svc, platform, listed_hosts]() {
      if (!forge_svc) return;
      for (const auto& h : listed_hosts) forge_svc->requestHostProbe(platform, h);
    });

    const bool reset_staged = snap.reset_keys.contains(self_key);
    const bool dirty = (reset_staged && isPluginFieldOverridden(p, self_key)) || (snap.hosts != saved_hosts);
    const bool valid = !snap.hosts.empty();

    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st, default_host, self_key](std::string_view key) mutable {
      if (key != self_key) return;
      auto d = draft_st.peek();
      d.hosts = {default_host};
      d.add_error.clear();
      d.reset_keys.emplace(self_key);
      draft_st.set(std::move(d));
    }};

    auto onAddHost = [ctrl, draft_st, is_github, en, self_key, other_hosts]() mutable {
      auto d = draft_st.peek();
      const std::string raw_u8 = trimAsciiCopy(utf::wideToUtf8(d.add_input));
      if (raw_u8.empty()) return;

      std::string norm;
      if (!normalizeAndValidateForgeHost(raw_u8, norm)) {
        d.add_error = std::wstring(is_github
                                       ? ctrl->tr(L"主机名格式无效，请输入纯域名或含端口主机名（如 github.example.com），不要包含 http(s):// 或路径。",
                                                  L"Invalid host name. Enter a plain hostname with optional port (e.g. github.example.com), without scheme or path.")
                                       : ctrl->tr(L"主机名格式无效，请输入纯域名或含端口主机名（如 gitlab.example.com），不要包含 http(s):// 或路径。",
                                                  L"Invalid host name. Enter a plain hostname with optional port (e.g. gitlab.example.com), without scheme or path."));
        draft_st.set(std::move(d));
        return;
      }
      if (std::find(d.hosts.begin(), d.hosts.end(), norm) != d.hosts.end()) {
        d.add_error = en ? (utf::utf8ToWide(norm) + L" is already in the list.")
                         : (utf::utf8ToWide(norm) + L" 已在列表中。");
        draft_st.set(std::move(d));
        return;
      }
      if (std::find(other_hosts.begin(), other_hosts.end(), norm) != other_hosts.end()) {
        d.add_error = is_github
                          ? (en ? (utf::utf8ToWide(norm) + L" is already used by the GitLab component.")
                                : (utf::utf8ToWide(norm) + L" 已由 GitLab 组件使用，不能重复配置为 GitHub 主机。"))
                          : (en ? (utf::utf8ToWide(norm) + L" is already used by the GitHub component.")
                                : (utf::utf8ToWide(norm) + L" 已由 GitHub 组件使用，不能重复配置为 GitLab 主机。"));
        draft_st.set(std::move(d));
        return;
      }

      d.hosts.push_back(std::move(norm));
      d.add_input.clear();
      d.add_error.clear();
      d.reset_keys.erase(self_key);
      draft_st.set(std::move(d));
    };

    // 保存配置后由上方 UseEffect 监听 listed_hosts 变化统一触发探测，避免重复探测
    auto onSave = [ctrl, self_key, reset_staged, hosts = snap.hosts]() mutable {
      nlohmann::json patch = nlohmann::json::object();
      if (reset_staged) patch[self_key] = nullptr;
      else patch[self_key] = hosts;
      ctrl->savePluginConfig("forge", std::move(patch));
    };

    auto onDiscard = [draft_st]() mutable {
      auto d = draft_st.peek();
      d.sig.clear();
      d.add_input.clear();
      d.add_error.clear();
      draft_st.set(std::move(d));
    };

    fx.frame(dirty, valid, std::move(onSave), [&]() {
      // 标题行：主机 + 覆盖重置角标 + 重新检测按钮
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
        renderModelsFieldLabel(ctrl->tr(L"主机", L"Hosts"), pal);
        el::ui::Box(el::Mod().growWeight(1.f));
        if (fx.isOverriddenDraft(self_key)) renderFieldResetBadge(ctrl, pal, self_key, fx.on_reset);
        if (forge_svc) {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(26.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, pal.border_card, 0.5f,
              el::ui::makeActivatableHandler([forge_svc, platform, listed_hosts]() {
                for (const auto& h : listed_hosts) forge_svc->requestHostProbe(platform, h);
              }),
              [&]() {
                renderDshIcon(DshIcon::Refresh, 12.f, pal.text_secondary);
                renderPluginFormText(ctrl->tr(L"重新检测", L"Recheck"), 12.f, 400, el::Tk::kColorTextSecondary);
              });
        }
      });

      // 主机列表（已配置主机 + GitLab 自动发现主机）
      const std::unordered_set<std::string> saved_set(saved_hosts.begin(), saved_hosts.end());
      const bool can_remove = snap.hosts.size() > 1;
      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        for (size_t i = 0; i < snap.hosts.size(); ++i) {
          const std::string& h = snap.hosts[i];
          renderForgeHostRow(
              ctrl, pal, is_github, h, saved_set.contains(h), false, can_remove, forge_svc,
              [draft_st, self_key, target = h]() mutable {
                auto d = draft_st.peek();
                if (d.hosts.size() <= 1) return;
                d.hosts.erase(std::remove(d.hosts.begin(), d.hosts.end(), target), d.hosts.end());
                d.reset_keys.erase(self_key);
                draft_st.set(std::move(d));
              });
          if (i + 1 < snap.hosts.size() || !auto_hosts.empty()) fx.divider();
        }

        for (size_t i = 0; i < auto_hosts.size(); ++i) {
          renderForgeHostRow(ctrl, pal, is_github, auto_hosts[i], true, true, false, forge_svc, {});
          if (i + 1 < auto_hosts.size()) fx.divider();
        }
      });

      // 添加企业自建域名输入行
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::InputProps in;
          in.value = snap.add_input;
          in.placeholder = is_github ? L"github.example.com" : L"gitlab.example.com";
          in.invalid = !snap.add_error.empty();
          in.size = el::ControlSize::Sm;
          in.onChange = [draft_st](std::wstring v) mutable {
            auto d = draft_st.peek();
            d.add_input = std::move(v);
            d.add_error.clear();
            draft_st.set(std::move(d));
          };
          in.onSubmit = onAddHost;
          el::ui::Input(in, el::Mod().growWeight(1.f));

          renderSecondaryOutlineBtn(pal, ctrl->tr(L"添加", L"Add"), true,
                                    trimWideCopy(snap.add_input).empty(), onAddHost);
        });

        if (!snap.add_error.empty()) {
          renderFieldHint(snap.add_error, true);
        } else {
          renderFieldHint(
              is_github
                  ? ctrl->tr(L"这些主机上的 PR 链接与 Git 远端会被识别。添加企业自建域名后，请在终端用 gh 登录。",
                             L"PR links and Git remotes on these hosts are recognized. After adding a host, sign in with gh in a terminal.")
                  : ctrl->tr(L"这些主机上的 MR 链接与 Git 远端会被识别。添加企业自建域名后，请在终端用 glab 登录。",
                             L"MR links and Git remotes on these hosts are recognized. After adding a host, sign in with glab in a terminal."));
        }
      });
    }, std::move(onDiscard));
  });
}

}  // namespace dsh::ui
