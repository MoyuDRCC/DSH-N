#include "ui/views/settings/settings_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/settings/models_catalog.h"
#include "ui/views/settings/models_auxiliary.h"
#include "ui/views/settings/models_editor.h"
#include "ui/views/settings/models_form_sections.h"
#include "ui/widgets/view_common.h"
#include "llm/provider_catalog.h"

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

bool providerHasConfiguredKey(const std::shared_ptr<AppController>& ctrl,
                              const std::string& provider_id,
                              const std::string& api_key_env) {
  if (!api_key_env.empty() && ctrl->describeCredentialRef(api_key_env).configured) {
    return true;
  }
  if (const auto* spec = findCatalogProviderSpec(provider_id)) {
    for (const auto& env_name : spec->env_fallbacks) {
      if (!env_name.empty() && ctrl->describeCredentialRef(env_name).configured) {
        return true;
      }
    }
  }
  return false;
}

void renderCredentialDot(bool configured,
                         const std::shared_ptr<AppController>& ctrl,
                         const DshPalette& pal,
                         bool show_missing_label = true) {
  el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
    renderDshTooltip(
        configured ? ctrl->tr(L"API 密钥已配置", L"API key configured")
                   : ctrl->tr(L"未配置 API 密钥", L"API key missing"),
        el::Placement::AboveCenter,
        [&]() {
          el::ui::Box(
              el::Mod()
                  .fixedWidth(8.f)
                  .fixedHeight(8.f)
                  .radius(4.f)
                  .background(configured ? pal.success : pal.danger));
        },
        {}, 300);
    if (!configured && show_missing_label) {
      el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
      mf.size = 12.f;
      el::ui::TextProps mp{ctrl->tr(L"缺少 API 密钥", L"API key missing"),
                           el::Tk::kFontBase, el::Tk::kColorDanger};
      mp.fontSpec = &mf;
      el::ui::Text(mp);
    }
  });
}

ProviderEditorDraft makeInitialCustomDraft() {
  ProviderEditorDraft d;
  d.target_id = "__add__";
  d.add_is_custom = true;
  d.protocol = L"openai-completions";
  d.key_ref = "CUSTOM_API_KEY";
  d.models_overridden = true;
  return d;
}

ProviderEditorDraft makeInitialCatalogDraft(const CatalogProviderSpec& spec) {
  auto d = makeDraftFromProvider(spec.profile);
  d.target_id = "__add__";
  d.add_is_custom = false;
  d.catalog_choice_id = spec.profile.provider_id;
  return d;
}

}  // namespace

void renderModelsSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  auto open_editor_id = el::ui::UseState(std::string{});  // "" | "deepseek-official" | provider_id | "__add__"
  auto row_draft_st = el::ui::UseState(ProviderEditorDraft{});
  auto setup_draft_st = el::ui::UseState(ProviderEditorDraft{});
  auto add_mode_custom = el::ui::UseState(false);
  // 第三方目录与自定义 API 各自保有独立草稿，切换 Tab 不丢失输入
  auto add_catalog_draft_st = el::ui::UseState(ProviderEditorDraft{});
  auto add_custom_draft_st = el::ui::UseState(makeInitialCustomDraft());
  auto dismissed_setup = el::ui::UseState(false);
  auto setup_initialized = el::ui::UseState(false);
  auto delete_target_id = el::ui::UseState(std::string{});
  auto saved_banner = el::ui::UseState(std::wstring{});
  auto did_auto_open = el::ui::UseState(false);

  // 支持启动参数预展开指定编辑器以便快速定位与视觉审查
  if (!did_auto_open.peek() && !ctrl->initialModelsEditor().empty()) {
    const std::string target = ctrl->initialModelsEditor();
    if (target == "deepseek-official") {
      did_auto_open.set(true);
      dismissed_setup.set(true);
      auto d = makeDraftForDeepSeek(ctrl->config());
      d.customized_open = true;
      row_draft_st.set(std::move(d));
      open_editor_id.set("deepseek-official");
    } else if (target == "__add__" || target == "__add_custom__") {
      did_auto_open.set(true);
      dismissed_setup.set(true);
      if (!builtinThirdPartyCatalogSpecs().empty()) {
        auto cd = makeInitialCatalogDraft(builtinThirdPartyCatalogSpecs().front());
        cd.customized_open = true;
        add_catalog_draft_st.set(std::move(cd));
      }
      auto cud = makeInitialCustomDraft();
      add_custom_draft_st.set(std::move(cud));
      add_mode_custom.set(target == "__add_custom__");
      open_editor_id.set("__add__");
    } else if (!ctrl->config().custom_providers.empty()) {
      did_auto_open.set(true);
      dismissed_setup.set(true);
      for (const auto& p : ctrl->config().custom_providers) {
        if (p.provider_id == target) {
          auto d = makeDraftFromProvider(p);
          d.customized_open = true;
          if (!d.models.empty()) d.expanded_model_idx = 0;
          row_draft_st.set(std::move(d));
          open_editor_id.set(p.provider_id);
          break;
        }
      }
    }
  }

  const std::string cur_open = open_editor_id.get();
  const bool signed_in = ctrl->accountSnapshot().signed_in;
  const bool ds_has_key = ctrl->describeCredentialRef("DEEPSEEK_API_KEY").configured;

  // 首次运行态判定（无任何可用提供商时直接展开 DeepSeek setupCard）
  bool any_usable = signed_in || ds_has_key;
  if (!any_usable) {
    for (const auto& p : ctrl->config().custom_providers) {
      if (ctrl->describeCredentialRef(p.api_key_env).configured) {
        any_usable = true;
        break;
      }
    }
  }
  const bool show_ds_setup = !any_usable && !dismissed_setup.get() && cur_open.empty();
  if (show_ds_setup && !setup_initialized.peek()) {
    setup_initialized.set(true);
    setup_draft_st.set(makeDraftForDeepSeek(ctrl->config()));
  }

  // 过滤尚未添加的内置目录提供商
  std::vector<CatalogProviderSpec> available_catalog;
  for (const auto& spec : builtinThirdPartyCatalogSpecs()) {
    bool exists = false;
    for (const auto& cp : ctrl->config().custom_providers) {
      if (cp.provider_id == spec.profile.provider_id) {
        exists = true;
        break;
      }
    }
    if (!exists) available_catalog.push_back(spec);
  }

  // 区块主间距 24px、行卡片间距 12px、最大宽 720px
  el::ui::Column(el::Mod().fillMaxWidth().maxSize(720.f, el::kInfinity).gapSize(24.f), [&]() {
    // 1) 顶部标题与说明
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 16.f;
      hf.weight = 500;
      el::ui::TextProps hp{ctrl->tr(L"模型", L"Models"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      hp.fontSpec = &hf;
      el::ui::Text(hp);

      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
      sf.size = 14.f;
      el::ui::TextProps sp{
          ctrl->tr(L"填入各提供商的 API 密钥即可使用其模型。",
                   L"Enter your API keys to use models from the following providers."),
          el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      sp.fontSpec = &sf;
      el::ui::Text(sp);
    });

    // 共享辅助模型默认行（自动/固定模型 + 推理等级）；任务覆盖行只出现在各自插件页。
    renderModelsAuxiliarySection(ctrl, pal);

    const std::wstring banner_text = saved_banner.get();
    if (!banner_text.empty()) {
      el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
      nf.size = 12.f;
      el::ui::TextProps np{banner_text, el::Tk::kFontBase, el::Tk::kColorSuccess};
      np.fontSpec = &nf;
      el::ui::Text(np);
    }

    // 2) 已配置提供商列表（rowCard：--dsw-radius-xl 20px、0.5px border_l4 描边；展开态切入 16px 无描边模块底）
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
      // 2a) DeepSeek 账号优先行（独立 Key 隔离 Tooltip 槽位）
      el::ui::Key(0x6473616363ULL, [&]() {
      if (signed_in) {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .background(pal.bg_elevated)
                .border(pal.border_l4, 0.5f)
                .radius(20.f)
                .padding(14.f, 12.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center),
            [&]() {
              el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
              nf.size = 14.f;
              nf.weight = 500;
              el::ui::TextProps np{ctrl->tr(L"DeepSeek 账号", L"DeepSeek Account"),
                                   el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              np.fontSpec = &nf;
              el::ui::Text(np);

              renderCredentialDot(true, ctrl, pal);
              el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
              af.size = 13.f;
              el::ui::TextProps ap{ctrl->tr(L"已登录", L"Signed in"), el::Tk::kFontBase, el::Tk::kColorSuccess};
              ap.fontSpec = &af;
              el::ui::Text(ap, el::Mod().growWeight(1.f));
            });
      }
      });

      // 2b) DeepSeek 官方行（独立 Key 隔离首启展开态与常规展开态 Hook 槽位）
      el::ui::Key(show_ds_setup ? 0x6473736574ULL : 0x6473726F77ULL, [&]() {
      if (show_ds_setup) {
        renderProviderEditorBody(
            ctrl, pal, setup_draft_st, open_editor_id, saved_banner,
            true, false, false, false, true,
            [dismissed_setup]() mutable { dismissed_setup.set(true); });
      } else {
        const bool ds_open = (cur_open == "deepseek-official");
        el::ui::Column(
            el::Mod()
                .fillMaxWidth()
                .background(ds_open ? pal.bg_module_platform : pal.bg_elevated)
                .border(ds_open ? el::Color(0u) : pal.border_l4, ds_open ? 0.f : 0.5f)
                .radius(20.f)
                .padding(ds_open ? 16.f : 14.f, ds_open ? 14.f : 12.f)
                .gapSize(16.f),
            [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                nf.size = 14.f;
                nf.weight = 500;
                el::ui::TextProps np{L"DeepSeek API", el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                np.fontSpec = &nf;
                el::ui::Text(np);

                // 已登录 DeepSeek 账号时请求走账号鉴权，不误报「缺少 API Key」红点
                renderCredentialDot(ds_has_key || signed_in, ctrl, pal, !ds_open && !signed_in);
                el::ui::Box(el::Mod().growWeight(1.f));

                if (!ds_open) {
                  renderSecondaryOutlineBtn(
                      pal, ctrl->tr(L"编辑", L"Edit"), true, false,
                      [ctrl, open_editor_id, row_draft_st, saved_banner]() mutable {
                        saved_banner.set(L"");
                        row_draft_st.set(makeDraftForDeepSeek(ctrl->config()));
                        open_editor_id.set("deepseek-official");
                      });
                }
              });

              el::ui::Key(0x647365646974ULL, [&]() {
                if (ds_open) {
                  renderProviderEditorBody(ctrl, pal, row_draft_st, open_editor_id, saved_banner,
                                           true, false, false, true, false);
                }
              });
            });
      }
      });

      // 2c) 已配置的第三方与自定义提供商行（精简行头：名称 + [自定义] + 8px 圆点 + 编辑 / 红色删除）
      for (const auto& p : ctrl->config().custom_providers) {
        const bool has_key = providerHasConfiguredKey(ctrl, p.provider_id, p.api_key_env);
        const bool row_open = (cur_open == p.provider_id);
        std::vector<std::string> stale_model_overrides;
        if (const auto* llm_spec = llm::findBuiltinProviderSpec(p.provider_id); llm_spec != nullptr) {
          for (const auto& [model_id, ignored] : p.model_overrides) {
            if (!llm::modelOverrideCatalogError(*llm_spec, model_id).empty()) {
              stale_model_overrides.push_back(model_id);
            }
          }
        }
        el::ui::Key(std::hash<std::string>{}("prov_row:" + p.provider_id), [&]() {
          el::ui::Column(
              el::Mod()
                  .fillMaxWidth()
                  .background(row_open ? pal.bg_module_platform : pal.bg_elevated)
                  .border(row_open ? el::Color(0u) : pal.border_l4, row_open ? 0.f : 0.5f)
                  .radius(20.f)
                  .padding(row_open ? 16.f : 14.f, row_open ? 14.f : 12.f)
                  .gapSize(16.f),
              [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                  const std::wstring dname = utf::utf8ToWide(
                      p.display_name.empty() ? p.provider_id : p.display_name);
                  el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                  pf.size = 14.f;
                  pf.weight = 500;
                  el::ui::TextProps ptp{dname, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  ptp.fontSpec = &pf;
                  el::ui::Text(ptp);

                  const bool is_catalog_route =
                      p.is_catalog || (findCatalogProviderSpec(p.provider_id) != nullptr);
                  if (!is_catalog_route) {
                    el::ui::Box(
                        el::Mod()
                            .border(pal.border_card, 0.5f)
                            .radius(4.f)
                            .padding(6.f, 1.f),
                        [&]() {
                          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                          tf.size = 11.f;
                          el::ui::TextProps tp{ctrl->tr(L"自定义", L"Custom"),
                                               el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          tp.fontSpec = &tf;
                          el::ui::Text(tp);
                        });
                  }

                  if (!p.api_key_env.empty()) {
                    renderCredentialDot(has_key, ctrl, pal, !row_open);
                  }
                  el::ui::Box(el::Mod().growWeight(1.f));

                  el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                    if (!row_open) {
                      renderSecondaryOutlineBtn(
                          pal, ctrl->tr(L"编辑", L"Edit"), true, false,
                          [p, open_editor_id, row_draft_st, saved_banner]() mutable {
                            saved_banner.set(L"");
                            row_draft_st.set(makeDraftFromProvider(p));
                            open_editor_id.set(p.provider_id);
                          });
                    }

                    renderDangerTextBtn(
                        pal, ctrl->tr(L"删除", L"Delete"), true, false,
                        [pid = p.provider_id, delete_target_id, saved_banner]() mutable {
                          saved_banner.set(L"");
                          delete_target_id.set(pid);
                        });
                  });
                });

                el::ui::Key(0x70726F766564ULL, [&]() {
                  if (row_open) {
                    const bool is_catalog_route =
                        p.is_catalog || (findCatalogProviderSpec(p.provider_id) != nullptr);
                    renderProviderEditorBody(ctrl, pal, row_draft_st, open_editor_id, saved_banner,
                                             false, !is_catalog_route, false, true, false);
                  }
                });
                if (!stale_model_overrides.empty()) {
                  std::wstring warning = std::wstring(ctrl->tr(
                      L"以下 modelOverrides 引用了目录中不存在的模型，将不会生效：",
                      L"These modelOverrides name models the installed catalog does not describe and are ignored: "));
                  for (size_t i = 0; i < stale_model_overrides.size(); ++i) {
                    if (i != 0) warning += L", ";
                    warning += utf::utf8ToWide(stale_model_overrides[i]);
                  }
                  el::FontSpec wf = el::Tok::font(el::Tk::kFontBase);
                  wf.size = 12.f;
                  el::ui::TextProps wp{warning, el::Tk::kFontBase, el::Tk::kColorDanger};
                  wp.fontSpec = &wf;
                  el::ui::Text(wp, el::Mod().fillMaxWidth());
                }
              });
        });
      }
    });

    // 3) 底部添加区（独立 Key 隔离与下方删除 Dialog 槽位；Catalog 与 Custom 页签分 Key 防输入框状态串台）
    el::ui::Key(cur_open == "__add__" ? 0x61646431ULL : 0x61646430ULL, [&]() {
    if (cur_open != "__add__") {
      renderDashedSlotBox(
          pal, 20.f, 44.f,
          [available_catalog, open_editor_id, add_catalog_draft_st, add_custom_draft_st,
           add_mode_custom, saved_banner, dismissed_setup]() mutable {
            saved_banner.set(L"");
            dismissed_setup.set(true);
            if (!available_catalog.empty()) {
              add_catalog_draft_st.set(makeInitialCatalogDraft(available_catalog.front()));
              add_mode_custom.set(false);
            } else {
              add_mode_custom.set(true);
            }
            add_custom_draft_st.set(makeInitialCustomDraft());
            open_editor_id.set("__add__");
          },
          [&]() {
            el::ui::Row(
                el::Mod().gapSize(6.f).alignItems(el::Align::Center),
                [&]() {
                  renderVecIcon(L"plus", 14.f, pal.text_primary);
                  el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                  bf.size = 14.f;
                  el::ui::TextProps bp{ctrl->tr(L"添加模型提供商", L"Add model provider"),
                                       el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  bp.fontSpec = &bf;
                  el::ui::Text(bp);
                });
          });
    } else {
      const bool is_custom_tab = add_mode_custom.get() || available_catalog.empty();
      const auto cat_snap = add_catalog_draft_st.get();
      const auto cust_snap = add_custom_draft_st.get();
      const bool switch_locked = cat_snap.fetching_models || cust_snap.fetching_models;

      el::ui::Column(
          el::Mod()
              .fillMaxWidth()
              .background(pal.bg_module_platform)
              .radius(16.f)
              .padding(16.f, 14.f)
              .gapSize(14.f),
          [&]() {
            // SegmentedControl 紧贴文案宽度 + 提示行
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
              std::vector<el::ui::SegmentedOption> mode_opts = {
                  {L"catalog", std::wstring(ctrl->tr(L"第三方模型提供商", L"Third-party model provider")),
                   {}, available_catalog.empty()},
                  {L"custom", std::wstring(ctrl->tr(L"自定义模型 API", L"Custom model API"))},
              };
              el::ui::SegmentedProps seg;
              seg.options = &mode_opts;
              seg.value = is_custom_tab ? L"custom" : L"catalog";
              seg.disabled = switch_locked;
              seg.onChange = [add_mode_custom](std::wstring next) mutable {
                add_mode_custom.set(next == L"custom");
              };
              el::ui::Row(el::Mod(), [&]() { el::ui::Segmented(seg); });

              el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
              hf.size = 12.f;
              el::ui::TextProps hp{
                  is_custom_tab
                      ? ctrl->tr(L"连接中转站、自部署服务或其他兼容 OpenAI / Anthropic / Gemini 协议的接口，需填写 API 地址、协议和模型。",
                                 L"Connect a relay, a self-hosted server, or any other OpenAI-, Anthropic-, or Gemini-compatible endpoint by its base URL, protocol, and models.")
                      : ctrl->tr(L"从内置目录中选择 OpenAI、Anthropic、Kimi 等提供商，填入其 API 密钥即可使用。",
                                 L"Pick OpenAI, Anthropic, Kimi, or another provider from the built-in catalog and enter its API key."),
                  el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              hp.fontSpec = &hf;
              el::ui::Text(hp, el::Mod().fillMaxWidth());
            });

            el::ui::Key((!is_custom_tab && !available_catalog.empty()) ? 0x61646463ULL : 0x61646475ULL, [&]() {
            if (!is_custom_tab && !available_catalog.empty()) {
              std::vector<el::ui::SelectOption> cat_opts;
              for (const auto& c : available_catalog) {
                cat_opts.push_back({utf::utf8ToWide(c.profile.display_name),
                                    utf::utf8ToWide(c.profile.provider_id)});
              }
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                renderModelsFieldLabel(ctrl->tr(L"提供商", L"Provider"), pal);
                el::ui::SelectProps cs;
                cs.options = &cat_opts;
                cs.value = utf::utf8ToWide(cat_snap.catalog_choice_id);
                cs.size = el::ControlSize::Md;
                cs.disabled = cat_snap.fetching_models;
                cs.onChange = [available_catalog, add_catalog_draft_st](std::wstring chosen_w) mutable {
                  const std::string cid = utf::wideToUtf8(chosen_w);
                  for (const auto& c : available_catalog) {
                    if (c.profile.provider_id == cid) {
                      add_catalog_draft_st.set(makeInitialCatalogDraft(c));
                      break;
                    }
                  }
                };
                el::ui::Select(cs, el::Mod().fixedWidth(240.f));
              });

              renderProviderEditorBody(ctrl, pal, add_catalog_draft_st, open_editor_id, saved_banner,
                                       false, false, true, true, false);
            } else {
              renderProviderEditorBody(ctrl, pal, add_custom_draft_st, open_editor_id, saved_banner,
                                       false, true, true, true, false);
            }
            });
          });
    }
    });

    // React 座位：模型页脚、提供商卡片、登录、引导与远程连接槽位（无条目时不占位）
    ctrl->uiPluginHost().renderSeat(
        pal,
        "settings.models.footer,settings.models.provider-card,settings.models.sign-in,settings.onboarding,settings.remoteConnection.content,settings.remoteConnection.extensions",
        36.f);
  });

  // 4) 删除提供商二次确认弹窗（独立 Key 隔离 6+ Dialog Hook）
  el::ui::Key(0x64656C646C67ULL, [&]() {
  const std::string del_id = delete_target_id.get();
  std::wstring del_label;
  bool del_has_managed_key = false;
  if (!del_id.empty()) {
    std::string del_key_env;
    for (const auto& p : ctrl->config().custom_providers) {
      if (p.provider_id == del_id) {
        del_label = utf::utf8ToWide(
            (p.display_name.empty() || p.display_name == p.provider_id)
                ? p.provider_id
                : (p.display_name + " (" + p.provider_id + ")"));
        del_key_env = p.api_key_env;
        break;
      }
    }
    if (!del_key_env.empty()) {
      // 仅当无其他自定义或内置提供商共享同一凭证引用时，才随提供商一并删除托管密钥
      bool shared_key = (del_key_env == "DEEPSEEK_API_KEY");
      if (!shared_key) {
        for (const auto& other : ctrl->config().custom_providers) {
          if (other.provider_id != del_id && other.api_key_env == del_key_env) {
            shared_key = true;
            break;
          }
        }
      }
      if (!shared_key) {
        const auto ci = ctrl->describeCredentialRef(del_key_env);
        del_has_managed_key =
            ci.configured && ci.source == compat::CredentialSource::ManagedFile;
      }
    }
  }
  const std::wstring del_dialog_title =
      trWithValue(ctrl, L"删除 {provider}？", L"Delete {provider}?", L"{provider}", del_label);
  const std::wstring del_confirm_label =
      trWithValue(ctrl, L"删除 {provider}", L"Delete {provider}", L"{provider}", del_label);
  el::ui::DialogProps dp;
  dp.title = del_dialog_title;
  dp.width = 460.f;
  dp.onClose = [delete_target_id]() mutable { delete_target_id.set(""); };
  el::ui::Dialog(
      dp,
      [&]() {
        const std::wstring desc =
            del_has_managed_key
                ? trWithValue(ctrl,
                              L"删除 {provider} 会移除其配置和存储的 API 密钥。",
                              L"Deleting {provider} removes its configuration and stored API key.",
                              L"{provider}", del_label)
                : trWithValue(ctrl,
                              L"删除 {provider} 会移除其配置；其使用的凭证（如有）由其他位置管理，将会保留。",
                              L"Deleting {provider} removes its configuration. Any credential it uses is managed elsewhere and will be kept.",
                              L"{provider}", del_label);
        el::ui::TextProps tp{desc, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        el::ui::Text(tp, el::Mod().fillMaxWidth());
      },
      !del_id.empty(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          renderSecondaryOutlineBtn(pal, ctrl->tr(L"取消", L"Cancel"), false, false,
                                    [delete_target_id]() mutable { delete_target_id.set(""); });

          renderDangerOutlineBtn(
              pal, del_confirm_label, false,
              [ctrl, del_id, del_has_managed_key, delete_target_id, open_editor_id]() mutable {
                if (open_editor_id.peek() == del_id) open_editor_id.set("");
                ctrl->removeCustomProvider(del_id, del_has_managed_key);
                delete_target_id.set("");
              });
        });
      });
  });
}

}  // namespace dsh::ui
