#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {
namespace {

std::vector<std::string> collectConfiguredMarketIndexes(const std::shared_ptr<AppController>& ctrl) {
  std::vector<std::string> out;
  auto info = ctrl->pluginManager().getPluginInfo("plugin-market");
  if (!info.has_value() || !info->current_config.is_object()) return out;
  const auto& cfg = info->current_config;
  auto pushUnique = [&](const std::string& raw) {
    const std::string s = trimAsciiCopy(raw);
    if (!s.empty() && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  };
  if (cfg.contains("indexes") && cfg["indexes"].is_array()) {
    for (const auto& item : cfg["indexes"]) {
      if (item.is_string()) pushUnique(item.get<std::string>());
    }
  }
  return out;
}

void saveMarketIndexesAndRefresh(const std::shared_ptr<AppController>& ctrl, const std::vector<std::string>& next) {
  ctrl->savePluginConfig("plugin-market", nlohmann::json{{"indexes", next}});
  if (auto msvc = ctrl->pluginManager().services().get<plugin::PluginMarketService>()) msvc->refreshCatalogAsync();
}

bool validateHttpIndexUrl(std::string_view url) {
  if (!(url.starts_with("http://") || url.starts_with("https://"))) return false;
  if (url.find('#') != std::string_view::npos || url.find(' ') != std::string_view::npos) return false;
  const std::string_view rest = url.substr(url.find("://") + 3);
  const size_t slash = rest.find('/');
  const std::string_view auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
  return !auth.empty() && auth.find('@') == std::string_view::npos;
}

// 编码 Git 索引源：git_ref 留空时不硬编码 main，直接由底层使用仓库默认分支（HEAD）
std::optional<std::string> encodeGitIndexSource(std::string_view raw_repo,
                                                std::string_view raw_path,
                                                std::string_view raw_ref) {
  std::string repo = trimAsciiCopy(raw_repo);
  if (repo.empty() || repo.find(' ') != std::string::npos || repo.find('#') != std::string::npos ||
      repo.find('?') != std::string::npos) {
    return std::nullopt;
  }
  if (repo.starts_with("git+")) repo.erase(0, 4);
  if (repo.starts_with("git@")) {
    const size_t colon = repo.find(':');
    if (colon == std::string::npos || colon + 1 >= repo.size()) return std::nullopt;
    repo = "ssh://" + repo.substr(0, colon) + "/" + repo.substr(colon + 1);
  }
  if (!(repo.starts_with("https://") || repo.starts_with("ssh://") || repo.starts_with("http://"))) {
    return std::nullopt;
  }

  std::string path = trimAsciiCopy(raw_path);
  while (!path.empty() && path.front() == '/') path.erase(path.begin());
  if (path.empty()) path = "index.json";
  if (path.find("..") != std::string::npos || path.find('#') != std::string::npos ||
      path.find('?') != std::string::npos || path.find('\\') != std::string::npos) {
    return std::nullopt;
  }

  const std::string ref = trimAsciiCopy(raw_ref);
  if (ref.find(' ') != std::string::npos || ref.find('#') != std::string::npos || ref.find('?') != std::string::npos) {
    return std::nullopt;
  }
  std::string out = "git+" + repo;
  if (!ref.empty()) out += "#" + ref;
  if (path != "index.json") out += "?path=" + path;
  return out;
}

// 从快照 source_metas 获取每源解析标题、插件数与单源错误；无标题时对 Git 源提取 owner/repo
struct SourceRowMeta {
  std::string title;
  std::string error;
  size_t plugin_count = 0;
  bool has_meta = false;
};

SourceRowMeta resolveSourceRowMeta(std::string_view src,
                                   const std::shared_ptr<const plugin::PluginMarketSnapshot>& msnap) {
  SourceRowMeta out;
  if (msnap) {
    for (const auto& sm : msnap->source_metas) {
      if (sm.url == src) {
        out.title = sm.title;
        out.error = sm.error;
        out.plugin_count = sm.plugin_count;
        out.has_meta = true;
        break;
      }
    }
    if (!out.has_meta) {
      for (const auto& entry : msnap->entries) {
        if (entry.source_registry == src) ++out.plugin_count;
      }
    }
  }
  if (!out.title.empty()) return out;

  std::string s(src);
  if (s.starts_with("git+")) s.erase(0, 4);
  if (const size_t q = s.find('?'); q != std::string::npos) s.erase(q);
  if (const size_t h = s.find('#'); h != std::string::npos) s.erase(h);
  if (const size_t scheme = s.find("://"); scheme != std::string::npos) {
    const size_t slash = s.find('/', scheme + 3);
    if (slash != std::string::npos && slash + 1 < s.size()) {
      std::string tail = s.substr(slash + 1);
      while (!tail.empty() && tail.back() == '/') tail.pop_back();
      if (tail.ends_with(".git")) tail.resize(tail.size() - 4);
      if (src.starts_with("git+") && !tail.empty()) out.title = std::move(tail);
    }
  }
  return out;
}

}  // namespace

void renderMarketSourcesModal(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<bool> open) {
  el::ui::Key(pluginFormKeyHash("market_sources_modal"), [&]() {
    auto is_git_mode = el::ui::UseState(false);
    auto url_draft = el::ui::UseState(std::wstring{});
    auto git_path_draft = el::ui::UseState(std::wstring(L"index.json"));
    auto git_ref_draft = el::ui::UseState(std::wstring{});
    auto err_msg = el::ui::UseState(std::wstring{});

    const std::vector<std::string> indexes = collectConfiguredMarketIndexes(ctrl);
    const bool git_mode = is_git_mode.get();
    auto msvc = ctrl->pluginManager().services().get<plugin::PluginMarketService>();
    const auto msnap = msvc ? msvc->snapshot() : nullptr;

    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"索引源", L"Index sources");
    dp.width = 520.f;
    dp.onClose = [open, err_msg]() mutable {
      err_msg.set(L"");
      open.set(false);
    };

    auto submitAdd = [ctrl, indexes, is_git_mode, url_draft, git_path_draft, git_ref_draft, err_msg]() mutable {
      const std::string raw_u = trimAsciiCopy(utf::wideToUtf8(url_draft.peek()));
      if (raw_u.empty()) return;

      std::string canonical;
      if (is_git_mode.peek() || raw_u.starts_with("git+") || raw_u.starts_with("git@") || raw_u.ends_with(".git")) {
        auto encoded = encodeGitIndexSource(raw_u, utf::wideToUtf8(git_path_draft.peek()),
                                            utf::wideToUtf8(git_ref_draft.peek()));
        if (!encoded.has_value()) {
          err_msg.set(std::wstring(ctrl->tr(L"请使用 HTTPS 或 SSH 仓库地址，并填写有效的索引路径和 Git 引用。",
                                            L"Use an HTTPS or SSH repository address and a valid index path and Git ref.")));
          return;
        }
        canonical = std::move(*encoded);
      } else if (!validateHttpIndexUrl(raw_u)) {
        err_msg.set(std::wstring(ctrl->tr(L"请使用 http 或 https 地址，且不要包含用户名、密码或 # 片段。",
                                          L"Use an http or https address without a user name, password, or # fragment.")));
        return;
      } else {
        canonical = raw_u;
      }

      if (std::find(indexes.begin(), indexes.end(), canonical) != indexes.end()) {
        err_msg.set(std::wstring(ctrl->tr(L"已添加过这个索引源。", L"This index source is already added.")));
        return;
      }
      auto next = indexes;
      next.push_back(std::move(canonical));
      saveMarketIndexesAndRefresh(ctrl, next);
      url_draft.set(L"");
      err_msg.set(L"");
    };

    auto renderModalInput = [&](std::string_view key, std::wstring_view label, el::State<std::wstring> st,
                                std::wstring_view ph, bool inv) {
      el::ui::Key(pluginFormKeyHash("sources_in:" + std::string(key)), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
          renderModelsFieldLabel(label, pal);
          el::ui::InputProps in;
          in.value = st.get();
          in.placeholder = ph;
          in.invalid = inv;
          in.onChange = [st, err_msg](std::wstring v) mutable {
            st.set(std::move(v));
            err_msg.set(L"");
          };
          in.onSubmit = submitAdd;
          el::ui::Input(in, el::Mod().fillMaxWidth());
        });
      });
    };

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(14.f), [&]() {
            renderFieldHint(ctrl->tr(L"可以从 JSON 地址或 Git 仓库添加插件索引。",
                                     L"Add a plugin index from a JSON address or a Git repository."));

            if (!indexes.empty()) {
              bool matched_row_error = false;
              el::ui::Key(pluginFormKeyHash("sources:list"), [&]() {
                el::ui::Column(
                    el::Mod()
                        .fillMaxWidth()
                        .background(pal.bg_subtle)
                        .border(pal.border_hairline, 1.f)
                        .radius(10.f)
                        .padding(12.f, 8.f)
                        .gapSize(6.f),
                    [&]() {
                      for (size_t i = 0; i < indexes.size(); ++i) {
                        const std::string& src = indexes[i];
                        const std::wstring src_w = utf::utf8ToWide(src);
                        const SourceRowMeta srm = resolveSourceRowMeta(src, msnap);
                        const std::string& src_title = srm.title;
                        const size_t entry_count = srm.plugin_count;
                        const bool has_src_err = !srm.error.empty();
                        if (has_src_err) matched_row_error = true;

                        el::ui::Key(pluginFormKeyHash("mkt_src_row:" + src), [&]() {
                          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                            el::ui::Row(
                                el::Mod().fillMaxWidth().padding(2.f, 4.f).gapSize(8.f).alignItems(el::Align::Center),
                                [&]() {
                                  renderPluginStatusTag(src.starts_with("git+") ? L"Git" : L"JSON",
                                                        PluginTagTone::Neutral, pal);
                                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                                    if (!src_title.empty()) {
                                      renderPluginFormText(utf::utf8ToWide(src_title), 12.5f, 500,
                                                           el::Tk::kColorTextPrimary, {}, false, true);
                                    }
                                    renderPluginFormText(src_w, 11.5f, 400,
                                                         src_title.empty() ? el::Tk::kColorTextPrimary
                                                                           : el::Tk::kColorTextSecondary,
                                                         {}, true, true, true);
                                  });
                                  if (msnap && msnap->fetching) {
                                    renderPluginStatusTag(ctrl->tr(L"同步中", L"Syncing"), PluginTagTone::Info, pal);
                                  } else if (has_src_err) {
                                    renderPluginStatusTag(ctrl->tr(L"失败", L"Error"), PluginTagTone::Danger, pal);
                                  } else if (entry_count > 0) {
                                    const std::wstring cnt_txt =
                                        ctrl->isEnglish() ? (std::to_wstring(entry_count) + L" plugins")
                                                          : (std::to_wstring(entry_count) + L" 项");
                                    renderPluginStatusTag(cnt_txt, PluginTagTone::Neutral, pal);
                                  }
                                  renderDangerTextBtn(pal, ctrl->tr(L"移除", L"Remove"), true, false,
                                                      [ctrl, indexes, i]() {
                                                        auto next = indexes;
                                                        if (i < next.size()) {
                                                          next.erase(next.begin() + static_cast<ptrdiff_t>(i));
                                                          saveMarketIndexesAndRefresh(ctrl, next);
                                                        }
                                                      });
                                });
                            if (has_src_err) {
                              renderFieldHint(utf::utf8ToWide(srm.error), true);
                            }
                            if (i + 1 < indexes.size()) {
                              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
                            }
                          });
                        });
                      }
                    });
              });
              if (msnap && !msnap->last_error.empty() && !matched_row_error) {
                renderFieldHint(utf::utf8ToWide(msnap->last_error), true);
              }
            }

            el::ui::Key(pluginFormKeyHash("sources:mode_tabs"), [&]() {
              el::ui::Row(
                  el::Mod()
                      .background(pal.bg_module_platform)
                      .radius(8.f)
                      .padding(3.f, 3.f)
                      .gapSize(2.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    for (const auto& [git_flag, lbl] : std::initializer_list<std::pair<bool, std::wstring_view>>{
                             {false, ctrl->tr(L"HTTP(S) JSON 索引", L"HTTP(S) JSON Index")},
                             {true, ctrl->tr(L"Git 仓库索引", L"Git Repository Index")}}) {
                      const bool on = (git_mode == git_flag);
                      el::ui::Key(pluginFormKeyHash(git_flag ? "sources:tab_git" : "sources:tab_http"), [&]() {
                        el::ui::Box(
                            el::Mod()
                                .growWeight(1.f)
                                .background(on ? pal.bg_elevated : el::Color(0u))
                                .border(pal.border_hairline, on ? 1.f : 0.f)
                                .radius(6.f)
                                .padding(10.f, 5.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            [is_git_mode, err_msg, flag = git_flag](el::Event& ev) mutable {
                              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                is_git_mode.set(flag);
                                err_msg.set(L"");
                                return true;
                              }
                              return false;
                            },
                            [&]() {
                              renderPluginFormText(lbl, 12.f, on ? 600 : 400,
                                                   on ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary);
                            });
                      });
                    }
                  });
            });

            el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
              renderModalInput("url",
                               git_mode ? ctrl->tr(L"仓库地址", L"Repository address")
                                        : ctrl->tr(L"源地址", L"Source address"),
                               url_draft,
                               git_mode ? L"https://github.com/owner/repository" : L"https://example.com/index.json",
                               !err_msg.get().empty());
              if (git_mode) {
                el::ui::Key(pluginFormKeyHash("sources:git_fields"), [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
                    el::ui::Box(el::Mod().growWeight(1.f), [&]() {
                      renderModalInput("git_path", ctrl->tr(L"索引文件路径", L"Index file path"), git_path_draft,
                                       L"index.json", false);
                    });
                    el::ui::Box(el::Mod().growWeight(1.f), [&]() {
                      renderModalInput("git_ref", ctrl->tr(L"Git 引用（可选）", L"Git ref (optional)"), git_ref_draft,
                                       ctrl->tr(L"留空使用默认分支", L"Default branch"), false);
                    });
                  });
                });
              }
              if (!err_msg.get().empty()) renderFieldHint(err_msg.get(), true);
            });

            renderNoticeBanner(
                pal,
                ctrl->tr(L"索引由第三方提供。只添加你信任的来源：其中的插件安装后以你的权限运行。",
                         L"Indexes come from third parties. Add only sources you trust: their plugins run with your permissions once installed."),
                true);
          });
        },
        open.get(),
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps close_btn;
            close_btn.label = ctrl->tr(L"关闭", L"Close");
            close_btn.onClick = [open, err_msg]() mutable {
              err_msg.set(L"");
              open.set(false);
            };
            el::ui::Button(close_btn);

            el::ui::ButtonProps add_btn;
            add_btn.label = ctrl->tr(L"+ 添加", L"+ Add");
            add_btn.type = el::ui::ButtonType::Primary;
            add_btn.disabled = trimWideCopy(url_draft.get()).empty();
            add_btn.onClick = submitAdd;
            el::ui::Button(add_btn);
          });
        });
  });
}

}  // namespace dsh::ui
