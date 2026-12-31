#include "ui/views/settings/models_form_sections.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>

namespace dsh::ui {

namespace {

std::wstring trWithValue(const std::shared_ptr<AppController>& ctrl, const wchar_t* zh, const wchar_t* en,
                          std::wstring_view token, std::wstring_view value) {
  std::wstring out(ctrl->tr(zh, en));
  const size_t pos = out.find(token);
  if (pos != std::wstring::npos) out.replace(pos, token.size(), value);
  return out;
}

std::wstring joinEnvVars(const std::vector<std::string>& envs, std::string_view fallback) {
  if (envs.empty()) return utf::utf8ToWide(fallback);
  std::string out;
  for (size_t i = 0; i < envs.size(); ++i) {
    if (i > 0) out += " / ";
    out += envs[i];
  }
  return utf::utf8ToWide(out);
}

std::string trimAsciiWs(std::string_view s) {
  const size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string_view::npos) return {};
  const size_t e = s.find_last_not_of(" \t\r\n");
  return std::string(s.substr(b, e - b + 1));
}

}  // namespace

void renderApiKeyField(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       el::State<ProviderEditorDraft> draft_st,
                       bool is_deepseek,
                       bool is_create_custom,
                       bool protocol_needs_key,
                       const std::wstring& key_error_msg) {
  const auto snap = draft_st.get();
  const auto cred_info = ctrl->describeCredentialRef(snap.key_ref);
  const bool has_saved_file_key =
      !is_create_custom && cred_info.configured &&
      cred_info.source == compat::CredentialSource::ManagedFile &&
      !snap.clear_saved_key;
  const bool showing_saved_mask = has_saved_file_key && snap.key_input.empty();

  // 组合 ? 认证帮助提示文案
  std::wstring key_help;
  if (!is_create_custom) {
    std::vector<std::string> env_list;
    if (is_deepseek) {
      env_list = {"DEEPSEEK_API_KEY"};
    } else if (const auto* spec = findCatalogProviderSpec(snap.target_id == "__add__" ? snap.catalog_choice_id : snap.target_id)) {
      env_list = spec->env_fallbacks;
    }
    const std::wstring envs_w = joinEnvVars(env_list, snap.key_ref);
    key_help = trWithValue(
        ctrl,
        L"优先使用已保存的凭据。此处显示的环境后备按以下顺序排列：{env}。来源依次为启动环境、$cwd/.env、$DSH_HOME/.env。",
        L"Saved credentials are used first. Environment fallbacks shown here, in order: {env}. Sources are launch environment, $cwd/.env, then $DSH_HOME/.env.",
        L"{env}", envs_w);
  }

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    renderModelsFieldLabel(ctrl->tr(L"API 密钥", L"API key"), pal, key_help);

    // 单输入框模式：已保存时直接显示掩码占位符，键入即替换，按 Backspace/Delete 标记清除
    const std::wstring ph =
        showing_saved_mask
            ? utf::utf8ToWide(cred_info.masked.empty() ? "••••••••" : cred_info.masked)
            : (is_create_custom
                   ? std::wstring(ctrl->tr(L"输入 API 密钥", L"Enter your API key"))
                   : trWithValue(ctrl, L"留空使用环境认证（{hint}）",
                                 L"Leave blank to use env as auth ({hint})", L"{hint}",
                                 utf::utf8ToWide(snap.key_ref)));

    el::ui::InputProps ki;
    ki.value = snap.key_input;
    ki.placeholder = ph;
    ki.password = true;
    ki.showPassword = !snap.key_input.empty();
    ki.size = el::ControlSize::Md;
    ki.invalid = !key_error_msg.empty();
    ki.onKeyDown = [draft_st, showing_saved_mask](el::Event& ev) mutable {
      if (showing_saved_mask &&
          (ev.vk == el::Key::kBack || ev.vk == el::Key::kDelete)) {
        auto d = draft_st.peek();
        d.clear_saved_key = true;
        d.key_input.clear();
        draft_st.set(std::move(d));
        return true;
      }
      return false;
    };
    ki.onChange = [draft_st](std::wstring v) mutable {
      auto d = draft_st.peek();
      d.key_input = std::move(v);
      if (!d.key_input.empty()) {
        d.clear_saved_key = false;
      }
      d.error_msg.clear();
      draft_st.set(std::move(d));
    };
    el::ui::Input(ki, el::Mod().fillMaxWidth());

    // 状态说明与校验提示行
    if (!key_error_msg.empty()) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{key_error_msg, el::Tk::kFontBase, el::Tk::kColorDanger};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().fillMaxWidth());
    } else if (protocol_needs_key && !has_saved_file_key && snap.key_input.empty() && !cred_info.configured) {
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 12.f;
      el::ui::TextProps hp{ctrl->tr(L"请输入 API 密钥后继续。", L"Enter an API key to continue."),
                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      hp.fontSpec = &hf;
      el::ui::Text(hp, el::Mod().fillMaxWidth());
    } else if (!is_create_custom) {
      std::wstring hint_txt;
      el::TokenId hint_tok = el::Tk::kColorTextPlaceholder;
      if (snap.clear_saved_key) {
        hint_txt = trWithValue(
            ctrl,
            L"保存以清除已保存的 API 密钥。之后使用环境认证（{hint}）。",
            L"Apply to clear the saved API key. Environment authentication will be used ({hint}).",
            L"{hint}", utf::utf8ToWide(snap.key_ref));
        hint_tok = el::Tk::kColorWarning;
      } else if (!snap.key_input.empty() && has_saved_file_key) {
        hint_txt = std::wstring(ctrl->tr(L"保存以替换已保存的 API 密钥。", L"Apply to replace the saved API key."));
      } else if (has_saved_file_key) {
        hint_txt = std::wstring(ctrl->tr(L"使用已保存的 API 密钥。", L"Use the existing saved API key."));
        hint_tok = el::Tk::kColorSuccess;
      } else if (cred_info.configured) {
        hint_txt = trWithValue(ctrl, L"已检测到环境变量（{hint}）",
                               L"Env var detected. ({hint})", L"{hint}",
                               utf::utf8ToWide(snap.key_ref));
        hint_tok = el::Tk::kColorSuccess;
      } else if (is_deepseek && ctrl->accountSnapshot().signed_in) {
        hint_txt = std::wstring(ctrl->tr(
            L"未设置独立 API 密钥；当前已登录 DeepSeek 账号，将自动通过账号令牌鉴权。",
            L"No API key stored; requests will authenticate via your signed-in DeepSeek account."));
        hint_tok = el::Tk::kColorSuccess;
      } else {
        hint_txt = trWithValue(
            ctrl,
            L"未检测到环境变量。请填写 API 密钥，或设置环境变量 {hint}。",
            L"Env var not detected. Enter an API key, or configure {hint} in your env.",
            L"{hint}", utf::utf8ToWide(snap.key_ref));
        hint_tok = el::Tk::kColorWarning;
      }
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 12.f;
      el::ui::TextProps hp{hint_txt, el::Tk::kFontBase, hint_tok};
      hp.fontSpec = &hf;
      el::ui::Text(hp, el::Mod().fillMaxWidth());
    }
  });
}

void renderRetryPolicyEditor(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             el::State<ProviderEditorDraft> draft_st,
                             const RetryPolicyDraftValidation& validation,
                             bool show_validation) {
  const auto snap = draft_st.get();
  const ModelTranslationFn tr = [ctrl](const wchar_t* zh, const wchar_t* en) {
    return std::wstring(ctrl->tr(zh, en));
  };
  const std::wstring transient = tr(L"仅临时错误", L"Transient errors");
  std::wstring default_mode_label = tr(L"默认（{mode}）", L"Default ({mode})");
  if (const size_t pos = default_mode_label.find(L"{mode}"); pos != std::wstring::npos) {
    default_mode_label.replace(pos, 6, transient);
  }
  const std::vector<el::ui::SelectOption> retry_modes = {
      {default_mode_label, L"default"},
      {transient, L"normal"},
      {tr(L"所有错误", L"All errors"), L"always"},
      {tr(L"不重试", L"Off (No retry)"), L"off"},
  };

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    renderModelsFieldLabel(ctrl->tr(L"重试策略", L"Retry policy"), pal);

    el::ui::SelectProps rs;
    rs.options = &retry_modes;
    rs.value = snap.retry_mode.empty() ? L"default" : snap.retry_mode;
    rs.size = el::ControlSize::Md;
    rs.onChange = [draft_st](std::wstring v) mutable {
      auto d = draft_st.peek();
      d.retry_mode = (v == L"default") ? L"" : std::move(v);
      draft_st.set(std::move(d));
    };
    el::ui::Select(rs, el::Mod().fixedWidth(240.f));

    if (snap.retry_mode == L"always") {
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 12.f;
      el::ui::TextProps hp{
          ctrl->tr(L"失败的请求会持续重试，直到成功或本轮被停止。",
                   L"Failed requests retry until they succeed or the turn is stopped."),
          el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      hp.fontSpec = &hf;
      el::ui::Text(hp, el::Mod().fillMaxWidth());
    }

    if (!snap.retry_mode.empty() && snap.retry_mode != L"off") {
      el::ui::Key(0x524554525901ULL, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 0.f).gapSize(12.f), [&]() {
        // normal 模式：最大重试次数 + 错误码勾选与自定义添加
        if (snap.retry_mode == L"normal") {
          el::ui::Key(0x524554525902ULL, [&]() {
          el::ui::Column(el::Mod().fixedWidth(160.f).gapSize(6.f), [&]() {
            renderModelsFieldLabel(ctrl->tr(L"最大重试次数", L"Max retries"), pal);
            el::ui::InputProps mr;
            mr.value = snap.retry_max_retries_text;
            mr.placeholder = L"5";
            mr.size = el::ControlSize::Md;
            mr.invalid = !validation.ok && validation.field == "maxRetries";
            mr.onChange = [draft_st](std::wstring v) mutable {
              auto d = draft_st.peek();
              d.retry_max_retries_text = std::move(v);
              draft_st.set(std::move(d));
            };
            el::ui::Input(mr, el::Mod().fillMaxWidth());
          });

          // 8 个内置错误码 + 用户已添加错误码（每行 3 列网格排布）
          const std::vector<std::string>& selected =
              snap.retry_codes_customized ? snap.retry_selected_codes : defaultRetryableCodes();
          std::vector<std::string> all_choices;
          std::unordered_set<std::string> seen;
          for (const auto& desc : builtinRetryCodeDescriptors()) {
            if (seen.insert(desc.code).second) all_choices.emplace_back(desc.code);
          }
          for (const auto& c : selected) {
            if (seen.insert(c).second) all_choices.push_back(c);
          }
          for (const auto& c : snap.retry_added_codes) {
            if (seen.insert(c).second) all_choices.push_back(c);
          }

          el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            renderModelsFieldLabel(ctrl->tr(L"错误码", L"Error codes"), pal);

            for (size_t row_start = 0; row_start < all_choices.size(); row_start += 3) {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
                for (size_t col = 0; col < 3; ++col) {
                  const size_t idx = row_start + col;
                  if (idx < all_choices.size()) {
                    const std::string& code = all_choices[idx];
                    const bool is_sel =
                        std::find(selected.begin(), selected.end(), code) != selected.end();
                    const std::wstring lbl = retryCodeDisplayLabel(code, tr);
                    el::ui::Row(el::Mod().growWeight(1.f).alignItems(el::Align::Center), [&]() {
                      renderMonochromeCheckbox(
                          pal, lbl, is_sel, (selected.size() == 1 && is_sel),
                          [draft_st, code](bool checked) mutable {
                            auto d = draft_st.peek();
                            if (!d.retry_codes_customized) {
                              d.retry_selected_codes = defaultRetryableCodes();
                              d.retry_codes_customized = true;
                            }
                            auto it = std::find(d.retry_selected_codes.begin(), d.retry_selected_codes.end(), code);
                            if (checked && it == d.retry_selected_codes.end()) {
                              d.retry_selected_codes.push_back(code);
                            } else if (!checked && it != d.retry_selected_codes.end() &&
                                       d.retry_selected_codes.size() > 1) {
                              d.retry_selected_codes.erase(it);
                            }
                            // 选回默认 5 个错误码时恢复为继承态
                            const auto& def_codes = defaultRetryableCodes();
                            if (d.retry_selected_codes.size() == def_codes.size()) {
                              bool matches_default = true;
                              for (const auto& dc : def_codes) {
                                if (std::find(d.retry_selected_codes.begin(), d.retry_selected_codes.end(), dc) ==
                                    d.retry_selected_codes.end()) {
                                  matches_default = false;
                                  break;
                                }
                              }
                              if (matches_default) {
                                d.retry_codes_customized = false;
                                d.retry_selected_codes.clear();
                              }
                            }
                            draft_st.set(std::move(d));
                          });
                    });
                  } else {
                    el::ui::Box(el::Mod().growWeight(1.f));
                  }
                }
              });
            }

            // 自定义错误码输入框 + 添加按钮
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              auto addCustomCode = [draft_st]() mutable {
                auto d = draft_st.peek();
                std::string code = utf::wideToUtf8(d.retry_custom_code_input);
                while (!code.empty() && (code.front() == ' ' || code.front() == '\t')) code.erase(code.begin());
                while (!code.empty() && (code.back() == ' ' || code.back() == '\t')) code.pop_back();
                if (code.empty()) return;
                if (!d.retry_codes_customized) {
                  d.retry_selected_codes = defaultRetryableCodes();
                  d.retry_codes_customized = true;
                }
                if (std::find(d.retry_added_codes.begin(), d.retry_added_codes.end(), code) ==
                    d.retry_added_codes.end()) {
                  d.retry_added_codes.push_back(code);
                }
                if (std::find(d.retry_selected_codes.begin(), d.retry_selected_codes.end(), code) ==
                    d.retry_selected_codes.end()) {
                  d.retry_selected_codes.push_back(code);
                }
                d.retry_custom_code_input.clear();
                draft_st.set(std::move(d));
              };

              el::ui::InputProps ci;
              ci.value = snap.retry_custom_code_input;
              ci.placeholder = ctrl->tr(L"自定义错误码", L"Custom error code");
              ci.size = el::ControlSize::Md;
              ci.onSubmit = addCustomCode;
              ci.onChange = [draft_st](std::wstring v) mutable {
                auto d = draft_st.peek();
                d.retry_custom_code_input = std::move(v);
                draft_st.set(std::move(d));
              };
              el::ui::Input(ci, el::Mod().growWeight(1.f));

              const std::string trimmed_c = utf::wideToUtf8(snap.retry_custom_code_input);
              const bool empty_c = trimmed_c.find_first_not_of(" \t\r\n") == std::string::npos;
              renderSecondaryOutlineBtn(pal, ctrl->tr(L"添加", L"Add"), true, empty_c, addCustomCode);
            });
          });
          });
        }

        // 折叠的「▸ 退避 (Backoff)」参数区（支持键盘焦点与回车/空格展开，含初始延迟 / 最大延迟 / 抖动比例）
        el::ui::Key(0x524554525903ULL, [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(24.f).padding(6.f, 0.f).gapSize(6.f)
                    .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                el::ui::makeActivatableHandler([draft_st]() mutable {
                  auto d = draft_st.peek();
                  d.retry_backoff_open = !d.retry_backoff_open;
                  draft_st.set(std::move(d));
                }),
                [&]() {
                  renderDshIcon(snap.retry_backoff_open ? DshIcon::ChevronDown : DshIcon::ChevronRight,
                                12.f, pal.text_tertiary);
                  el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                  bf.size = 12.f;
                  el::ui::TextProps bp{ctrl->tr(L"退避", L"Backoff"),
                                       el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                  bp.fontSpec = &bf;
                  el::ui::Text(bp);
                },
                pal.bg_active, true);
          });

          if (snap.retry_backoff_open) {
            el::ui::Key(0x524554525904ULL, [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::End), [&]() {
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderModelsFieldLabel(ctrl->tr(L"初始延迟 (ms)", L"Initial delay (ms)"), pal);
                el::ui::InputProps idl;
                idl.value = snap.retry_initial_delay_text;
                idl.placeholder = L"500";
                idl.size = el::ControlSize::Md;
                idl.invalid = !validation.ok && validation.field == "initialDelayMs";
                idl.onChange = [draft_st](std::wstring v) mutable {
                  auto d = draft_st.peek();
                  d.retry_initial_delay_text = std::move(v);
                  draft_st.set(std::move(d));
                };
                el::ui::Input(idl, el::Mod().fillMaxWidth());
              });

              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderModelsFieldLabel(ctrl->tr(L"最大延迟 (ms)", L"Max delay (ms)"), pal);
                el::ui::InputProps mdl;
                mdl.value = snap.retry_max_delay_text;
                mdl.placeholder = L"10000";
                mdl.size = el::ControlSize::Md;
                mdl.invalid = !validation.ok && validation.field == "maxDelayMs";
                mdl.onChange = [draft_st](std::wstring v) mutable {
                  auto d = draft_st.peek();
                  d.retry_max_delay_text = std::move(v);
                  draft_st.set(std::move(d));
                };
                el::ui::Input(mdl, el::Mod().fillMaxWidth());
              });

              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderModelsFieldLabel(ctrl->tr(L"抖动比例", L"Jitter ratio"), pal);
                el::ui::InputProps jtr;
                jtr.value = snap.retry_jitter_text;
                jtr.placeholder = L"0.1";
                jtr.size = el::ControlSize::Md;
                jtr.invalid = !validation.ok && validation.field == "jitterRatio";
                jtr.onChange = [draft_st](std::wstring v) mutable {
                  auto d = draft_st.peek();
                  d.retry_jitter_text = std::move(v);
                  draft_st.set(std::move(d));
                };
                el::ui::Input(jtr, el::Mod().fillMaxWidth());
              });
            });
            });
          }
        });
        });
      });
      });
    }

    if (show_validation && !validation.ok && !validation.message.empty()) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{validation.message, el::Tk::kFontBase, el::Tk::kColorDanger};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().fillMaxWidth());
    }
  });
}

void renderModelReasoningEfforts(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 el::State<ProviderEditorDraft> draft_st,
                                 size_t model_idx,
                                 const ProtocolReasoningRule& rule) {
  const auto snap = draft_st.get();
  if (model_idx >= snap.models.size() || rule.levels.empty()) return;
  const auto& m = snap.models[model_idx];
  const std::wstring help_text = std::wstring(ctrl->tr(
      L"API 参数值会写入请求的推理强度字段（如 OpenAI 的 reasoning_effort），默认与档位名相同；如有不同，以模型提供商的 API 文档为准。只有模型支持关闭思考时才添加 Off。它的参数值可以留空：留空时发送 API 协议自带的关闭指令，协议没有则不发送；填写后，接受参数值的协议会原样发送。",
      L"The API value is sent in the request's reasoning-effort field, such as OpenAI's reasoning_effort. It defaults to the level name; if the model provider's API documentation specifies another value, use that. Add Off only if the model can turn reasoning off. Its API value is optional: when empty, the API protocol's own off instruction is sent, if any; when filled, protocols that accept a value send it as written."));

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    // 顶部行：推理等级 + 可点击/键盘可聚焦的 ? 富文本提示 + 黑白高对比开关 Switch
    el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
      el::ui::Row(el::Mod().growWeight(1.f).gapSize(4.f).alignItems(el::Align::Center), [&]() {
        el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
        lf.size = 13.f;
        lf.weight = 400;
        el::ui::TextProps ltp{ctrl->tr(L"推理等级", L"Reasoning levels"),
                              el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        ltp.fontSpec = &lf;
        el::ui::Text(ltp);

        DshRichTooltipOpts tip_opts;
        tip_opts.placement = el::Placement::AboveStart;
        tip_opts.delay_ms = 250;
        tip_opts.max_width = 360.f;
        tip_opts.open_on_click = true;
        renderDshRichTooltip(help_text, tip_opts, [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedWidth(20.f).fixedHeight(20.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, nullptr,
              [&]() { renderDshIcon(DshIcon::InfoCircle, 12.f, pal.text_muted); },
              pal.bg_active, false);
        });
      });

      renderMonochromeSwitch(
          pal, m.has_reasoning_efforts, false,
          [draft_st, model_idx, rule](bool on) mutable {
            auto d = draft_st.peek();
            if (model_idx >= d.models.size()) return;
            syncDraftCapacityTexts(d);
            auto& tm = d.models[model_idx];
            auto& euids = d.model_effort_uids[model_idx];
            d.models_overridden = true;
            tm.reasoning_efforts_specified = true;
            tm.has_reasoning_efforts = on;
            if (on && tm.reasoning_efforts.empty()) {
              // 仅预填 low/medium/high，Off 需由用户在模型支持关闭思考时手动添加
              static constexpr const char* kInitial[] = {"low", "medium", "high"};
              for (const char* lvl : kInitial) {
                if (std::find(rule.levels.begin(), rule.levels.end(), lvl) != rule.levels.end()) {
                  tm.reasoning_efforts.emplace_back(lvl, std::string(lvl));
                  euids.push_back(d.next_effort_row_uid++);
                }
              }
            } else if (!on) {
              tm.reasoning_efforts.clear();
              euids.clear();
            }
            draft_st.set(std::move(d));
          });
    });

    if (!m.has_reasoning_efforts) return;

    std::unordered_set<std::string> used;
    for (const auto& [lvl, _] : m.reasoning_efforts) used.insert(lvl);

    if (!m.reasoning_efforts.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
        cf.size = 12.f;
        el::ui::TextProps lp{ctrl->tr(L"档位", L"Level"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        lp.fontSpec = &cf;
        el::ui::Text(lp, el::Mod().growWeight(1.f));

        el::ui::TextProps vp{ctrl->tr(L"API 参数值", L"API value"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        vp.fontSpec = &cf;
        el::ui::Text(vp, el::Mod().growWeight(1.f));

        el::ui::Box(el::Mod().fixedWidth(28.f));
      });
    }

    bool any_outside = false;
    bool any_missing_val = false;
    bool has_non_off = false;

    for (size_t eidx = 0; eidx < m.reasoning_efforts.size(); ++eidx) {
      const auto& [lvl, wire] = m.reasoning_efforts[eidx];
      const bool in_rule = std::find(rule.levels.begin(), rule.levels.end(), lvl) != rule.levels.end();
      if (rule.levels_only && (!in_rule || wire != lvl)) any_outside = true;
      if (lvl != "off") {
        has_non_off = true;
        if (trimAsciiWs(wire).empty()) any_missing_val = true;
      }

      std::vector<el::ui::SelectOption> row_opts;
      if (!in_rule) {
        const std::wstring lw = utf::utf8ToWide(lvl);
        row_opts.push_back({lw, lw});
      }
      for (const auto& cand : rule.levels) {
        if (cand == lvl || !used.contains(cand)) {
          const std::wstring cw = utf::utf8ToWide(cand);
          row_opts.push_back({cw, cw});
        }
      }

      // 按稳定行 UID 作为 Key（独立于模型索引与行序），删行或拖拽模型均不发生焦点/状态串位
      const uint64_t effort_uid =
          (model_idx < snap.model_effort_uids.size() && eidx < snap.model_effort_uids[model_idx].size())
              ? snap.model_effort_uids[model_idx][eidx]
              : ((static_cast<uint64_t>(model_idx) << 32) | static_cast<uint64_t>(eidx) | 0x8000000000000000ULL);
      el::ui::Key(0xEFFE000000000000ULL ^ effort_uid, [&]() {
        // 聚焦编辑缓冲：仅键入期间按本地缓冲展示，非编辑态直接以草稿 wire 为唯一数据源
        auto editing = el::ui::UseState(false);
        auto edit_buf = el::ui::UseState(std::wstring{});
        const std::wstring display_val = editing.get() ? edit_buf.get() : utf::utf8ToWide(wire);

        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          el::ui::SelectProps ls;
          ls.options = &row_opts;
          ls.value = utf::utf8ToWide(lvl);
          ls.size = el::ControlSize::Md;
          ls.onChange = [draft_st, model_idx, eidx, rule, editing](std::wstring next_w) mutable {
            auto d = draft_st.peek();
            if (model_idx >= d.models.size() || eidx >= d.models[model_idx].reasoning_efforts.size()) return;
            auto& entry = d.models[model_idx].reasoning_efforts[eidx];
            const std::string from = entry.first;
            const std::string old_wire = entry.second;
            const std::string to = utf::wideToUtf8(next_w);
            const bool carry = !rule.levels_only && !old_wire.empty() && old_wire != from &&
                               from != "off" && to != "off";
            entry.first = to;
            entry.second = carry ? old_wire : (to == "off" ? std::string{} : to);
            editing.set(false);
            d.models[model_idx].reasoning_efforts_specified = true;
            d.models_overridden = true;
            draft_st.set(std::move(d));
          };
          el::ui::Select(ls, el::Mod().growWeight(1.f));

          const std::wstring lvl_w = utf::utf8ToWide(lvl);
          el::ui::InputProps vi;
          vi.value = display_val;
          vi.placeholder = (lvl == "off") ? ctrl->tr(L"可选", L"Optional") : std::wstring_view(lvl_w);
          vi.size = el::ControlSize::Md;
          vi.disabled = rule.levels_only;
          vi.invalid = (lvl != "off" && trimAsciiWs(wire).empty()) ||
                       (rule.levels_only && (!in_rule || wire != lvl));
          vi.onChange = [draft_st, model_idx, eidx, editing, edit_buf](std::wstring v) mutable {
            editing.set(true);
            edit_buf.set(v);
            auto d = draft_st.peek();
            if (model_idx >= d.models.size() || eidx >= d.models[model_idx].reasoning_efforts.size()) return;
            auto& entry = d.models[model_idx].reasoning_efforts[eidx];
            const std::string u8 = utf::wideToUtf8(v);
            const std::string trimmed = trimAsciiWs(u8);
            // 非 Off 档位清空时草稿侧回退为默认档位名，保留输入框空态等待继续键入，避免误报红锁保存
            entry.second = (entry.first != "off" && trimmed.empty()) ? entry.first : u8;
            d.models[model_idx].reasoning_efforts_specified = true;
            d.models_overridden = true;
            draft_st.set(std::move(d));
          };
          vi.onBlur = [draft_st, model_idx, eidx, editing, edit_buf]() mutable {
            if (!editing.peek()) return;
            editing.set(false);
            auto d = draft_st.peek();
            if (model_idx >= d.models.size() || eidx >= d.models[model_idx].reasoning_efforts.size()) return;
            auto& entry = d.models[model_idx].reasoning_efforts[eidx];
            const std::string trimmed = trimAsciiWs(utf::wideToUtf8(edit_buf.peek()));
            // 失焦时统一清理首尾空白；Off 留空归为空串（序列化为 null），其余档位留空回填档位名
            const std::string normalized =
                trimmed.empty() ? ((entry.first == "off") ? std::string{} : entry.first) : trimmed;
            if (normalized != entry.second) {
              entry.second = normalized;
              draft_st.set(std::move(d));
            }
          };
          // 禁用态直接复用 el::ui::Input 内置禁用配色，避免二次叠乘 opacity 导致对比度过低
          el::ui::Input(vi, el::Mod().growWeight(1.f));

          renderDshTooltip(
              ctrl->tr(L"移除档位", L"Remove level"), el::Placement::AboveCenter,
              [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fixedWidth(28.f)
                        .fixedHeight(28.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.hover_danger, 8.f, el::Color(0u), 0.f,
                    el::ui::makeActivatableHandler([draft_st, model_idx, eidx]() mutable {
                      auto d = draft_st.peek();
                      if (model_idx < d.models.size() && eidx < d.models[model_idx].reasoning_efforts.size()) {
                        syncDraftCapacityTexts(d);
                        auto& vec = d.models[model_idx].reasoning_efforts;
                        vec.erase(vec.begin() + static_cast<ptrdiff_t>(eidx));
                        auto& euids = d.model_effort_uids[model_idx];
                        if (eidx < euids.size()) euids.erase(euids.begin() + static_cast<ptrdiff_t>(eidx));
                        d.models[model_idx].reasoning_efforts_specified = true;
                        d.models_overridden = true;
                        draft_st.set(std::move(d));
                      }
                    }),
                    [&]() { renderDshIcon(DshIcon::Trash, 13.5f, pal.text_tertiary); },
                    pal.bg_active, true);
              });
        });
      });
    }

    // 实时校验错误提示
    std::wstring err_txt;
    if (any_outside) {
      err_txt = std::wstring(ctrl->tr(
          L"此 API 协议仅接受 minimal、low、medium、high 和 xhigh 档位，且每个档位的 API 参数值须与档位名称相同。请修改或删除其他档位。",
          L"This API protocol accepts only the minimal, low, medium, high, and xhigh levels, each with its level name as the API value. Change or remove the other levels."));
    } else if (any_missing_val) {
      err_txt = std::wstring(ctrl->tr(
          L"Off 以外的档位都需要填写 API 参数值，且参数值不能为空字符串。",
          L"Every level besides Off needs an API value, and no value can be empty."));
    } else if (!has_non_off) {
      err_txt = std::wstring(ctrl->tr(
          L"至少添加一个 Off 以外的档位；不需要思考请关闭推理等级。",
          L"Add at least one level besides Off, or turn reasoning levels off."));
    }
    if (!err_txt.empty()) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{err_txt, el::Tk::kFontBase, el::Tk::kColorDanger};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().fillMaxWidth());
    }

    // 「+ 添加档位」按钮（自适应内容宽度）
    bool all_used = true;
    for (const auto& cand : rule.levels) {
      if (!used.contains(cand)) {
        all_used = false;
        break;
      }
    }
    el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod()
              .fixedHeight(30.f)
              .padding(10.f, 0.f)
              .gapSize(6.f)
              .opacity(all_used ? 0.4f : 1.f)
              .alignItems(el::Align::Center)
              .cursorShape(all_used ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
          el::Color(0u), all_used ? el::Color(0u) : pal.bg_hover, 10.f, pal.border_card, 1.f,
          all_used ? el::EventFn{} : el::ui::makeActivatableHandler([draft_st, model_idx, rule]() mutable {
            auto d = draft_st.peek();
            if (model_idx >= d.models.size()) return;
            auto& vec = d.models[model_idx].reasoning_efforts;
            std::unordered_set<std::string> cur_used;
            int highest = -1;
            for (const auto& [lv, _] : vec) {
              cur_used.insert(lv);
              auto it = std::find(rule.levels.begin(), rule.levels.end(), lv);
              if (it != rule.levels.end()) {
                highest = std::max(highest, static_cast<int>(it - rule.levels.begin()));
              }
            }
            std::string picked;
            for (int i = highest + 1; i < static_cast<int>(rule.levels.size()); ++i) {
              if (!cur_used.contains(rule.levels[static_cast<size_t>(i)])) {
                picked = rule.levels[static_cast<size_t>(i)];
                break;
              }
            }
            if (picked.empty()) {
              for (const auto& cand : rule.levels) {
                if (!cur_used.contains(cand)) {
                  picked = cand;
                  break;
                }
              }
            }
            if (!picked.empty()) {
              syncDraftCapacityTexts(d);
              d.models[model_idx].reasoning_efforts.emplace_back(picked, picked == "off" ? std::string{} : picked);
              d.model_effort_uids[model_idx].push_back(d.next_effort_row_uid++);
              d.models[model_idx].reasoning_efforts_specified = true;
              d.models_overridden = true;
              draft_st.set(std::move(d));
            }
          }),
          [&]() {
            renderVecIcon(L"plus", 12.f, pal.text_primary);
            el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
            af.size = 12.f;
            el::ui::TextProps ap{ctrl->tr(L"添加档位", L"Add level"),
                                 el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            ap.fontSpec = &af;
            el::ui::Text(ap);
          },
          pal.bg_active, !all_used, all_used);
    });
  });
}

}  // namespace dsh::ui
