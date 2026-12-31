#include "ui/views/settings/models_editor.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "llm/provider_catalog.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/settings/models_form_sections.h"
#include "ui/widgets/view_common.h"

#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

std::string trimUtf8(std::string s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.erase(s.begin());
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.pop_back();
  }
  return s;
}

bool parseDecimalStrict(std::wstring_view raw, double& out_val) {
  std::string s = trimUtf8(utf::wideToUtf8(raw));
  if (s.empty()) return false;
  char* end = nullptr;
  const double v = std::strtod(s.c_str(), &end);
  if (end != s.c_str() + s.size() || !std::isfinite(v)) return false;
  out_val = v;
  return true;
}

void populateRetryDraft(ProviderEditorDraft& d, const compat::RetryPolicyConfig& rp) {
  d.retry_mode = utf::utf8ToWide(rp.mode);
  d.retry_max_retries_text = rp.max_retries.has_value() ? std::to_wstring(*rp.max_retries) : L"";
  d.retry_selected_codes = rp.retryable_codes;
  d.retry_codes_customized = !rp.retryable_codes.empty();
  d.retry_initial_delay_text = rp.initial_delay_ms.has_value() ? std::to_wstring(*rp.initial_delay_ms) : L"";
  d.retry_max_delay_text = rp.max_delay_ms.has_value() ? std::to_wstring(*rp.max_delay_ms) : L"";
  if (rp.jitter_ratio.has_value()) {
    std::string js = std::to_string(*rp.jitter_ratio);
    while (js.find('.') != std::string::npos && (js.back() == '0' || js.back() == '.')) {
      const bool dot = (js.back() == '.');
      js.pop_back();
      if (dot) break;
    }
    d.retry_jitter_text = utf::utf8ToWide(js);
  }
  d.retry_backoff_open =
      rp.initial_delay_ms.has_value() || rp.max_delay_ms.has_value() || rp.jitter_ratio.has_value();
}

std::wstring trModelValue(const ModelTranslationFn& tr, const wchar_t* zh, const wchar_t* en,
                          std::wstring_view token, std::wstring_view value) {
  std::wstring out = tr(zh, en);
  const size_t pos = out.find(token);
  if (pos != std::wstring::npos) out.replace(pos, token.size(), value);
  return out;
}

}  // namespace

void syncDraftCapacityTexts(ProviderEditorDraft& d) {
  if (d.model_capacity_texts.size() != d.models.size()) {
    d.model_capacity_texts.resize(d.models.size());
    for (size_t i = 0; i < d.models.size(); ++i) {
      if (d.model_capacity_texts[i].first.empty() && d.models[i].context_window > 0) {
        d.model_capacity_texts[i].first = formatCapacityShort(d.models[i].context_window);
      }
      if (d.model_capacity_texts[i].second.empty() && d.models[i].max_tokens > 0) {
        d.model_capacity_texts[i].second = formatCapacityShort(d.models[i].max_tokens);
      }
    }
  }
  while (d.model_row_uids.size() < d.models.size()) {
    d.model_row_uids.push_back(d.next_model_row_uid++);
  }
  if (d.model_row_uids.size() > d.models.size()) {
    d.model_row_uids.resize(d.models.size());
  }
  d.model_effort_uids.resize(d.models.size());
  for (size_t i = 0; i < d.models.size(); ++i) {
    auto& euids = d.model_effort_uids[i];
    const size_t n = d.models[i].reasoning_efforts.size();
    while (euids.size() < n) euids.push_back(d.next_effort_row_uid++);
    if (euids.size() > n) euids.resize(n);
  }
}

ProviderEditorDraft makeDraftFromProvider(const compat::ModelRouteProfile& p) {
  ProviderEditorDraft d;
  d.target_id = p.provider_id;
  d.route_id = utf::utf8ToWide(p.provider_id);
  d.display_name = utf::utf8ToWide(p.display_name);
  d.protocol = utf::utf8ToWide(p.protocol.empty() ? "openai-completions" : p.protocol);
  d.base_url = utf::utf8ToWide(p.base_url);
  const auto* catalog_provider = llm::findBuiltinProviderSpec(p.provider_id);
  // 目录路由未写 apiKeyEnv 时用目录统一挑选的 ref 做展示/探测；保存时仍保持省略（见保存分支）。
  d.key_ref = !p.api_key_env.empty()
                  ? p.api_key_env
                  : (catalog_provider != nullptr ? catalogApiKeyEnvRef(p.provider_id)
                                                 : deriveKeyRefFromRoute(p.provider_id));
  d.models_overridden = p.models_overridden;
  d.models = p.models;
  // 按 llm 目录的协议支持信息过滤草稿（UI 的 builtinThirdPartyCatalogSpecs 已剔除不支持 provider；
  // 这里兼容配置中已展开的 models）；最小配置仍以目录模型补齐草稿，避免显示为空列表。
  if (catalog_provider != nullptr) {
    // 目录路由 models: [] 等同省略：空数组按继承目录处理，不视为“已自定义为空目录”。
    if (p.models.empty()) d.models_overridden = false;
    const bool route_override = p.api_explicit && !p.protocol.empty();
    const bool route_override_supported = route_override && llm::isSupportedCatalogProtocol(p.protocol);
    if (d.models.empty() && !d.models_overridden) {
      for (const auto& cm : catalog_provider->models) {
        if (route_override ? route_override_supported : llm::isSupportedCatalogProtocol(cm.protocol)) {
          d.models.push_back(llm::builtinModelToDefinition(cm));
        }
      }
    } else {
      std::erase_if(d.models, [&](const compat::ModelDefinition& def) {
        if (route_override) return !route_override_supported;
        const auto* cm = llm::findBuiltinModelSpec(*catalog_provider, def.id);
        return cm != nullptr && !llm::isSupportedCatalogProtocol(cm->protocol);
      });
    }
  }
  populateRetryDraft(d, p.retry_policy);
  syncDraftCapacityTexts(d);
  return d;
}

ProviderEditorDraft makeDraftForDeepSeek(const compat::NativeUiConfig& cfg) {
  ProviderEditorDraft d;
  d.target_id = "deepseek-official";
  d.route_id = L"deepseek-official";
  d.display_name = L"DeepSeek API";
  d.protocol = L"deepseek-messages";
  d.base_url = utf::utf8ToWide(cfg.deepseek_base_url);
  d.key_ref = "DEEPSEEK_API_KEY";
  // 空 models 列表等同省略，继承默认目录。
  d.models_overridden = cfg.deepseek_models_overridden && !cfg.deepseek_models.empty();
  d.models = d.models_overridden ? cfg.deepseek_models : defaultDeepSeekCatalog();
  populateRetryDraft(d, cfg.deepseek_retry_policy);
  syncDraftCapacityTexts(d);
  return d;
}

RetryPolicyDraftValidation evaluateRetryPolicyDraft(const ProviderEditorDraft& d,
                                                    bool is_english,
                                                    compat::RetryPolicyConfig* out_cfg) {
  return evaluateRetryPolicyDraft(d, ModelTranslationFn([is_english](const wchar_t* zh, const wchar_t* en) {
                                    return std::wstring(is_english ? en : zh);
                                  }),
                                  out_cfg);
}

RetryPolicyDraftValidation evaluateRetryPolicyDraft(const ProviderEditorDraft& d,
                                                    const ModelTranslationFn& tr,
                                                    compat::RetryPolicyConfig* out_cfg) {
  constexpr double kMaxTimerDelayMs = 2'147'483'647.0;
  constexpr double kMaxRetriesLimit = 2'147'483'647.0;
  compat::RetryPolicyConfig cfg;
  if (d.retry_mode.empty()) {
    if (out_cfg) *out_cfg = cfg;
    return {};
  }
  cfg.mode = utf::wideToUtf8(d.retry_mode);
  if (cfg.mode != "normal" && cfg.mode != "always" && cfg.mode != "off") {
    return {false, tr(L"不支持的重试策略模式。", L"Unsupported retry policy mode."), "mode"};
  }
  if (cfg.mode == "off") {
    if (out_cfg) *out_cfg = std::move(cfg);
    return {};
  }

  if (cfg.mode == "normal") {
    const std::string mr_s = trimUtf8(utf::wideToUtf8(d.retry_max_retries_text));
    if (!mr_s.empty()) {
      double v = 0.0;
      if (!parseDecimalStrict(d.retry_max_retries_text, v)) {
        return {false, tr(L"请输入数字。", L"Enter a number."), "maxRetries"};
      }
      if (std::floor(v) != v) {
        return {false, tr(L"请输入整数。", L"Enter a whole number."), "maxRetries"};
      }
      if (v < 0.0) {
        return {false, trModelValue(tr, L"不能小于 {min}。", L"Must be at least {min}.", L"{min}", L"0"),
                "maxRetries"};
      }
      if (v > kMaxRetriesLimit) {
        return {false, trModelValue(tr, L"不能大于 {max}。", L"Must be at most {max}.", L"{max}",
                                     L"2147483647"),
                "maxRetries"};
      }
      cfg.max_retries = static_cast<int>(v);
    }
    if (d.retry_codes_customized) {
      if (d.retry_selected_codes.empty()) {
        return {false, tr(L"错误码必须是非空文本。", L"Error codes must be non-empty text."), "retryableCodes"};
      }
      cfg.retryable_codes = d.retry_selected_codes;
    }
  }

  double init_val = 500.0;
  double max_val = 10'000.0;
  if (!trimUtf8(utf::wideToUtf8(d.retry_initial_delay_text)).empty()) {
    if (!parseDecimalStrict(d.retry_initial_delay_text, init_val)) {
      return {false, tr(L"请输入数字。", L"Enter a number."), "initialDelayMs"};
    }
    if (init_val <= 0.0) {
      return {false, tr(L"必须大于 0。", L"Must be greater than 0."), "initialDelayMs"};
    }
    if (init_val > kMaxTimerDelayMs) {
      const std::wstring ms = tr(L"毫秒", L"ms");
      return {false, trModelValue(tr, L"不能大于 {max}。", L"Must be at most {max}.", L"{max}",
                                   L"2147483647 " + ms),
              "initialDelayMs"};
    }
    cfg.initial_delay_ms = static_cast<int>(std::llround(init_val));
  }
  if (!trimUtf8(utf::wideToUtf8(d.retry_max_delay_text)).empty()) {
    if (!parseDecimalStrict(d.retry_max_delay_text, max_val)) {
      return {false, tr(L"请输入数字。", L"Enter a number."), "maxDelayMs"};
    }
    if (max_val <= 0.0) {
      return {false, tr(L"必须大于 0。", L"Must be greater than 0."), "maxDelayMs"};
    }
    if (max_val > kMaxTimerDelayMs) {
      const std::wstring ms = tr(L"毫秒", L"ms");
      return {false, trModelValue(tr, L"不能大于 {max}。", L"Must be at most {max}.", L"{max}",
                                   L"2147483647 " + ms),
              "maxDelayMs"};
    }
    cfg.max_delay_ms = static_cast<int>(std::llround(max_val));
  }
  if (init_val > max_val) {
    return {false, tr(L"初始延迟不能大于最大延迟。", L"Initial delay cannot exceed max delay."),
            "initialDelayMs"};
  }
  if (!trimUtf8(utf::wideToUtf8(d.retry_jitter_text)).empty()) {
    double jv = 0.0;
    if (!parseDecimalStrict(d.retry_jitter_text, jv)) {
      return {false, tr(L"请输入数字。", L"Enter a number."), "jitterRatio"};
    }
    if (jv < 0.0) {
      return {false, trModelValue(tr, L"不能小于 {min}。", L"Must be at least {min}.", L"{min}", L"0"),
              "jitterRatio"};
    }
    if (jv > 1.0) {
      return {false, trModelValue(tr, L"不能大于 {max}。", L"Must be at most {max}.", L"{max}", L"1"),
              "jitterRatio"};
    }
    cfg.jitter_ratio = jv;
  }

  if (out_cfg) *out_cfg = std::move(cfg);
  return {};
}

void renderProviderEditorBody(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<ProviderEditorDraft> draft_st,
                              el::State<std::string> open_editor_id,
                              el::State<std::wstring> saved_banner,
                              bool is_deepseek,
                              bool is_custom_declared,
                              bool is_create_mode,
                              bool nested_in_card,
                              bool show_editor_title,
                              std::function<void()> on_close_override) {
  const auto snap = draft_st.get();
  const ModelTranslationFn tr = [ctrl](const wchar_t* zh, const wchar_t* en) {
    return std::wstring(ctrl->tr(zh, en));
  };
  const std::string proto_u = utf::wideToUtf8(snap.protocol);
  // 目录路由的推理档位来自 pi-ai 1.12.0 快照（逐模型精确档位）；手写协议的严格档位约束只用于自定义路由，避免编辑目录路由被误阻断。
  const auto reasoning_rule = is_custom_declared ? protocolReasoningRule(proto_u) : ProtocolReasoningRule{};
  const bool is_create_custom = is_create_mode && is_custom_declared;
  // 目录提供商在本构建没有任何已实现协议的模型（bedrock/vertex/mistral/interactions/codex/radius 等）→ 禁止探测与保存并明确提示。
  bool catalog_protocol_unsupported = false;
  if (!is_custom_declared && !is_deepseek) {
    const std::string cid = (snap.target_id == "__add__") ? snap.catalog_choice_id : snap.target_id;
    if (const auto* llm_spec = llm::findBuiltinProviderSpec(cid)) {
      bool any_supported = false;
      for (const auto& cm : llm_spec->models) {
        if (llm::isSupportedCatalogProtocol(cm.protocol)) { any_supported = true; break; }
      }
      catalog_protocol_unsupported = !any_supported;
    }
  }

  // 实时校验状态（决定底部提交按钮禁用态与下一步提示 hint）
  const std::string route_u = utf::wideToUtf8(snap.route_id);
  const bool route_invalid = is_create_custom && !route_u.empty() && !isValidRouteId(route_u);
  bool route_taken = false;
  if (is_create_custom && !route_u.empty()) {
    if (route_u == "deepseek-official" || route_u == "deepseek-account") route_taken = true;
    for (const auto& existing : ctrl->config().custom_providers) {
      if (existing.provider_id == route_u) {
        route_taken = true;
        break;
      }
    }
  }

  const std::string base_u = trimUtf8(utf::wideToUtf8(snap.base_url));
  const bool base_url_invalid = !base_u.empty() && !isValidHttpUrl(base_u);
  const std::wstring key_err = validateApiKeyDraft(snap.key_input, is_create_custom, tr);

  const auto cred_info = ctrl->describeCredentialRef(snap.key_ref);
  const bool has_existing_key =
      !is_create_custom && cred_info.configured && !snap.clear_saved_key;
  const bool has_typed_key = !trimUtf8(utf::wideToUtf8(snap.key_input)).empty();
  const bool needs_key = !is_deepseek && protocolNeedsKey(proto_u);
  // 经 CredentialStore 统一检测进程环境、.env 及目录 env_fallbacks 回退（清除托管密钥后仍可用时放行）
  bool env_fallback_exists = cred_info.has_env_fallback;
  if (!env_fallback_exists && !is_custom_declared && !is_deepseek) {
    const std::string cid = (snap.target_id == "__add__") ? snap.catalog_choice_id : snap.target_id;
    if (const auto* spec = findCatalogProviderSpec(cid)) {
      for (const auto& fb : spec->env_fallbacks) {
        if (fb == snap.key_ref) continue;
        if (ctrl->describeCredentialRef(fb).configured) {
          env_fallback_exists = true;
          break;
        }
      }
    }
  }
  const bool allow_clear_saved = !is_create_custom && snap.clear_saved_key && env_fallback_exists;
  const bool proto_key_missing = needs_key && !has_existing_key && !has_typed_key && !allow_clear_saved;

  const auto retry_val = evaluateRetryPolicyDraft(snap, tr);
  const auto models_val = validateModelsList(
      snap.models, snap.model_capacity_texts, !is_deepseek, reasoning_rule, tr);

  bool submit_disabled = !key_err.empty() || proto_key_missing || !retry_val.ok || !models_val.ok || base_url_invalid;
  if (catalog_protocol_unsupported) submit_disabled = true;
  if (is_create_custom) {
    if (route_u.empty() || route_invalid || route_taken || base_u.empty() || snap.models.empty()) {
      submit_disabled = true;
    }
  }

  // 计算底部引导提示（未满足前置条件时温和提示下一步，不打印多余空行）
  std::wstring bottom_hint;
  if (snap.error_msg.empty() && key_err.empty() && !proto_key_missing &&
      !route_invalid && !route_taken && !base_url_invalid) {
    if (is_create_custom && !route_u.empty() && base_u.empty()) {
      bottom_hint = std::wstring(ctrl->tr(L"自定义模型 API 需要填写 API 地址。", L"A custom provider needs a base URL."));
    } else if (!models_val.ok) {
      bottom_hint = std::wstring(ctrl->tr(L"模型 ", L"Model ")) + std::to_wstring(models_val.index + 1) +
                    L": " + models_val.message;
    } else if (is_create_custom && !route_u.empty() && snap.models.empty()) {
      bottom_hint = std::wstring(ctrl->tr(L"自定义模型 API 至少需要一个模型。", L"A custom provider needs at least one model."));
    }
  }

  const bool probe_blocked = base_url_invalid || !key_err.empty() || snap.clear_saved_key || catalog_protocol_unsupported;
  std::wstring probe_blocked_tip;
  if (base_url_invalid) probe_blocked_tip = std::wstring(ctrl->tr(L"请输入有效的 HTTP 或 HTTPS 地址。", L"Enter a valid HTTP or HTTPS URL."));
  else if (snap.clear_saved_key) probe_blocked_tip = std::wstring(ctrl->tr(L"保存以清除已保存的 API 密钥。", L"Apply to clear the saved API key."));
  else if (catalog_protocol_unsupported) probe_blocked_tip = std::wstring(ctrl->tr(L"此提供商的协议当前版本尚未支持，无法获取或保存模型。", L"This provider uses a protocol this build does not implement yet; model discovery is unavailable."));
  else probe_blocked_tip = key_err;

  el::Modifier root_mod = el::Mod().fillMaxWidth().gapSize(14.f);
  if (!nested_in_card) {
    // 编辑器底色：浅色 #F5F6F7 / 深色 #353638（比弹窗底亮一层），16px 圆角
    root_mod.background(pal.bg_module_platform).radius(16.f).padding(16.f, 14.f);
  }

  el::ui::Column(root_mod, [&]() {
    if (show_editor_title) {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
        const std::wstring title_w = snap.display_name.empty() ? snap.route_id : snap.display_name;
        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
        tf.size = 14.f;
        tf.weight = 500;
        el::ui::TextProps tp{title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &tf;
        el::ui::Text(tp);

        if (!snap.route_id.empty() && snap.route_id != title_w) {
          el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
          rf.size = 12.f;
          el::ui::TextProps rp{snap.route_id, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          rp.fontSpec = &rf;
          el::ui::Text(rp);
        }
      });
    }

    // 分支 A：新建自定义模型 API（单列垂直堆叠）
    if (is_create_custom) {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        renderModelsFieldLabel(L"Provider ID", pal);
        el::ui::InputProps rid_in;
        rid_in.value = snap.route_id;
        rid_in.placeholder = L"acme-gateway";
        rid_in.size = el::ControlSize::Md;
        rid_in.invalid = route_invalid || route_taken;
        rid_in.onChange = [draft_st](std::wstring v) mutable {
          auto d = draft_st.peek();
          d.route_id = std::move(v);
          d.key_ref = deriveKeyRefFromRoute(utf::wideToUtf8(d.route_id));
          d.error_msg.clear();
          draft_st.set(std::move(d));
        };
        el::ui::Input(rid_in, el::Mod().fillMaxWidth());

        const std::wstring route_msg =
            route_invalid
                ? std::wstring(ctrl->tr(L"需以小写字母开头，之后可用小写字母、数字和短横线。",
                                        L"Start with a lowercase letter; then lowercase letters, digits, and dashes."))
                : route_taken
                      ? std::wstring(ctrl->tr(L"已有提供商使用了这个 ID。", L"A provider already uses this ID."))
                      : std::wstring(ctrl->tr(L"以小写字母开头的标识，在请求中唯一标识该提供商，并用于派生凭据名。",
                                              L"Lowercase identifier, starting with a letter, that uniquely names this provider."));
        el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
        hf.size = 12.f;
        el::ui::TextProps hp{route_msg, el::Tk::kFontBase,
                             (route_invalid || route_taken) ? el::Tk::kColorDanger : el::Tk::kColorTextPlaceholder};
        hp.fontSpec = &hf;
        el::ui::Text(hp, el::Mod().fillMaxWidth());
      });

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        renderModelsFieldLabel(ctrl->tr(L"显示名称", L"Display name"), pal);
        el::ui::InputProps dn_in;
        dn_in.value = snap.display_name;
        dn_in.placeholder = snap.route_id.empty() ? ctrl->tr(L"显示名称", L"Display name") : snap.route_id;
        dn_in.size = el::ControlSize::Md;
        dn_in.onChange = [draft_st](std::wstring v) mutable {
          auto d = draft_st.peek();
          d.display_name = std::move(v);
          draft_st.set(std::move(d));
        };
        el::ui::Input(dn_in, el::Mod().fillMaxWidth());
      });

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        renderModelsFieldLabel(ctrl->tr(L"API 地址", L"Base URL"), pal);
        const std::wstring url_ph = protocolBaseUrlPlaceholder(proto_u);
        el::ui::InputProps bu_in;
        bu_in.value = snap.base_url;
        bu_in.placeholder = url_ph;
        bu_in.size = el::ControlSize::Md;
        bu_in.invalid = base_url_invalid;
        bu_in.onChange = [draft_st](std::wstring v) mutable {
          auto d = draft_st.peek();
          d.base_url = std::move(v);
          draft_st.set(std::move(d));
        };
        el::ui::Input(bu_in, el::Mod().fillMaxWidth());

        if (base_url_invalid) {
          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
          ef.size = 12.f;
          el::ui::TextProps ep{ctrl->tr(L"请输入有效的 HTTP 或 HTTPS 地址。", L"Enter a valid HTTP or HTTPS URL."),
                               el::Tk::kFontBase, el::Tk::kColorDanger};
          ep.fontSpec = &ef;
          el::ui::Text(ep, el::Mod().fillMaxWidth());
        }
      });

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        renderModelsFieldLabel(ctrl->tr(L"API 协议", L"API protocol"), pal);
        el::ui::SelectProps ps;
        ps.options = &supportedModelProtocolOptions();
        ps.value = snap.protocol;
        ps.size = el::ControlSize::Md;
        ps.onChange = [draft_st](std::wstring v) mutable {
          auto d = draft_st.peek();
          d.protocol = std::move(v);
          draft_st.set(std::move(d));
        };
        el::ui::Select(ps, el::Mod().fixedWidth(240.f));
      });

      renderApiKeyField(ctrl, pal, draft_st, false, true, needs_key, key_err);
      renderModelCatalogEditor(ctrl, pal, draft_st, false, true, true, reasoning_rule,
                               probe_blocked, probe_blocked_tip);
    } else {
      // 分支 B：编辑已有提供商或添加内置目录提供商（API Key -> 模型目录默认展开 -> 自定义高级折叠）
      renderApiKeyField(ctrl, pal, draft_st, is_deepseek, false, needs_key, key_err);

      // 模型目录编辑器置于顶层默认展开，无需先展开“自定义设置”
      renderModelCatalogEditor(ctrl, pal, draft_st, is_deepseek, is_custom_declared, false,
                               reasoning_rule, probe_blocked, probe_blocked_tip);

      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().padding(4.f, 2.f).gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
          el::ui::makeActivatableHandler([draft_st]() mutable {
            auto d = draft_st.peek();
            d.customized_open = !d.customized_open;
            draft_st.set(std::move(d));
          }),
          [&]() {
            renderDshIcon(snap.customized_open ? DshIcon::ChevronDown : DshIcon::ChevronRight,
                          12.5f, pal.text_secondary);
            el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
            cf.size = 12.f;
            cf.weight = 500;
            el::ui::TextProps cp{ctrl->tr(L"自定义设置", L"Customized settings"),
                                 el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            cp.fontSpec = &cf;
            el::ui::Text(cp);
          },
          pal.bg_active, true);

      el::ui::Key(0x63757374ULL, [&]() {
      if (snap.customized_open) {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          if (is_custom_declared) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"显示名称", L"Display name"), pal);
              el::ui::InputProps dn_in;
              dn_in.value = snap.display_name;
              dn_in.placeholder = snap.route_id;
              dn_in.size = el::ControlSize::Md;
              dn_in.onChange = [draft_st](std::wstring v) mutable {
                auto d = draft_st.peek();
                d.display_name = std::move(v);
                draft_st.set(std::move(d));
              };
              el::ui::Input(dn_in, el::Mod().fillMaxWidth());
            });
          }

          el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
            renderModelsFieldLabel(ctrl->tr(L"API 地址", L"Base URL"), pal);
            std::wstring url_ph = protocolBaseUrlPlaceholder(proto_u);
            if (is_deepseek) {
              url_ph = std::wstring(ctrl->tr(
                  L"https://api.deepseek.com/anthropic（默认使用环境 DEEPSEEK_BASE_URL）",
                  L"https://api.deepseek.com/anthropic (Default to use DEEPSEEK_BASE_URL)"));
            } else if (const auto* spec = findCatalogProviderSpec(
                           snap.target_id == "__add__" ? snap.catalog_choice_id : snap.target_id)) {
              if (!spec->profile.base_url.empty()) url_ph = utf::utf8ToWide(spec->profile.base_url);
            }
            el::ui::InputProps bu_in;
            bu_in.value = snap.base_url;
            bu_in.placeholder = url_ph;
            bu_in.size = el::ControlSize::Md;
            bu_in.invalid = base_url_invalid;
            bu_in.onChange = [draft_st](std::wstring v) mutable {
              auto d = draft_st.peek();
              d.base_url = std::move(v);
              draft_st.set(std::move(d));
            };
            el::ui::Input(bu_in, el::Mod().fillMaxWidth());

            if (base_url_invalid) {
              el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
              ef.size = 12.f;
              el::ui::TextProps ep{ctrl->tr(L"请输入有效的 HTTP 或 HTTPS 地址。", L"Enter a valid HTTP or HTTPS URL."),
                                   el::Tk::kFontBase, el::Tk::kColorDanger};
              ep.fontSpec = &ef;
              el::ui::Text(ep, el::Mod().fillMaxWidth());
            } else if (is_deepseek) {
              el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
              hf.size = 12.f;
              el::ui::TextProps hp{
                  ctrl->tr(L"请填写兼容 Anthropic Messages 协议的 API 地址。",
                           L"Use an API endpoint compatible with Anthropic Messages."),
                  el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              hp.fontSpec = &hf;
              el::ui::Text(hp, el::Mod().fillMaxWidth());
            }
          });

          // 自定义声明路由展示 API 协议选择（紧跟 API 地址下方，宽限 240px）
          if (is_custom_declared) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              renderModelsFieldLabel(ctrl->tr(L"API 协议", L"API protocol"), pal);
              el::ui::SelectProps ps;
              ps.options = &supportedModelProtocolOptions();
              ps.value = snap.protocol;
              ps.size = el::ControlSize::Md;
              ps.onChange = [draft_st](std::wstring v) mutable {
                auto d = draft_st.peek();
                d.protocol = std::move(v);
                draft_st.set(std::move(d));
              };
              el::ui::Select(ps, el::Mod().fixedWidth(240.f));
            });
          }

          // 重试策略：DeepSeek 官方与第三方/自定义均提供完整配置
          renderRetryPolicyEditor(ctrl, pal, draft_st, retry_val, true);
        });
      }
      });
    }

    if (!snap.error_msg.empty()) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{snap.error_msg, el::Tk::kFontBase, el::Tk::kColorDanger};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().fillMaxWidth());
    } else if (base_url_invalid && !snap.customized_open && !is_create_custom) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{ctrl->tr(L"自定义设置中的 API 地址格式无效，请展开修正。",
                                    L"Invalid Base URL in Customized settings. Expand to fix."),
                           el::Tk::kFontBase, el::Tk::kColorDanger};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().fillMaxWidth());
    } else if (!retry_val.ok && !snap.customized_open && !is_create_custom) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{retry_val.message, el::Tk::kFontBase, el::Tk::kColorDanger};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().fillMaxWidth());
    } else if (!bottom_hint.empty()) {
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 12.f;
      el::ui::TextProps hp{bottom_hint, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      hp.fontSpec = &hf;
      el::ui::Text(hp, el::Mod().fillMaxWidth());
    }

    // 底部操作行（左侧轮廓「取消」，右侧高对比主按钮「保存 / 创建提供商」）
    el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End).gapSize(8.f), [&]() {
      renderSecondaryOutlineBtn(pal, ctrl->tr(L"取消", L"Cancel"), false, false,
                                [open_editor_id, on_close_override]() mutable {
                                  if (on_close_override) on_close_override();
                                  else open_editor_id.set("");
                                });

      renderPrimaryActionBtn(
          pal,
          is_create_custom ? ctrl->tr(L"创建提供商", L"Create provider") : ctrl->tr(L"保存", L"Apply"),
          submit_disabled,
          [ctrl, draft_st, open_editor_id, saved_banner, is_deepseek, is_custom_declared,
           is_create_mode, on_close_override]() mutable {
            auto d = draft_st.peek();
            // 校验与落盘前统一裁剪各模型推理参数值首尾空白（防止未失焦直接提交带空格值）
            for (auto& m : d.models) {
              for (auto& [lvl, wire] : m.reasoning_efforts) {
                wire = trimUtf8(wire);
              }
            }
            const ModelTranslationFn tr = [ctrl](const wchar_t* zh, const wchar_t* en) {
              return std::wstring(ctrl->tr(zh, en));
            };
            // 与渲染期一致：仅自定义声明路由套用严格协议档位约束；目录路由的档位来自 pi-ai 1.12.0 逐模型快照（Gemini 可有自定义 wire 值）。
            const auto rule = is_custom_declared ? protocolReasoningRule(utf::wideToUtf8(d.protocol)) : ProtocolReasoningRule{};
            const auto mval = validateModelsList(d.models, d.model_capacity_texts, !is_deepseek, rule, tr);
            if (!mval.ok) {
              d.error_msg = std::wstring(ctrl->tr(L"模型 ", L"Model ")) +
                            std::to_wstring(mval.index + 1) + L": " + mval.message;
              draft_st.set(std::move(d));
              return;
            }
            compat::RetryPolicyConfig rp_cfg;
            const auto rval = evaluateRetryPolicyDraft(d, tr, &rp_cfg);
            if (!rval.ok) {
              d.error_msg = rval.message;
              draft_st.set(std::move(d));
              return;
            }

            for (auto& m : d.models) {
              m.id = trimUtf8(m.id);
              if (m.name.empty()) m.name = m.id;
            }

            const std::string key_val = trimUtf8(utf::wideToUtf8(d.key_input));
            if (is_deepseek) {
              if (d.clear_saved_key) ctrl->unsetCredentialRef("DEEPSEEK_API_KEY");
              else if (!key_val.empty()) ctrl->saveCredentialRef("DEEPSEEK_API_KEY", key_val);
              // 空模型目录等同省略：继承默认模型，不写回 models: []。
              const bool ds_keep_overridden = d.models_overridden && !d.models.empty();
              ctrl->saveDeepSeekOfficialSettings(trimUtf8(utf::wideToUtf8(d.base_url)),
                                                 ds_keep_overridden, d.models, rp_cfg);
              saved_banner.set(std::wstring(ctrl->tr(L"已保存 DeepSeek。", L"Saved DeepSeek.")));
              if (on_close_override) on_close_override();
              else open_editor_id.set("");
              return;
            }

            const std::string pid = trimUtf8(utf::wideToUtf8(d.route_id));
            if (!isValidRouteId(pid)) {
              d.error_msg = tr(L"需以小写字母开头，之后可用小写字母、数字和短横线。",
                               L"Start with a lowercase letter; then lowercase letters, digits, and dashes.");
              draft_st.set(std::move(d));
              return;
            }

            compat::ModelRouteProfile prof;
            prof.provider_id = pid;
            const std::string dname_u = trimUtf8(utf::wideToUtf8(d.display_name));
            prof.display_name = dname_u.empty() ? pid : dname_u;
            prof.protocol = utf::wideToUtf8(d.protocol);
            // 自定义声明路由必须显式写 api；目录路由的协议来自目录逐模型数据，仅原配置显式 api 覆盖时保留标记。
            prof.api_explicit = is_custom_declared;
            prof.base_url = trimUtf8(utf::wideToUtf8(d.base_url));
            const compat::ModelRouteProfile* existing_provider = nullptr;
            for (const auto& existing : ctrl->config().custom_providers) {
              if (existing.provider_id == pid) {
                existing_provider = &existing;
                break;
              }
            }
            if (!is_custom_declared) {
              // 目录路由：apiKeyEnv 仅在原配置已显式设置、或用户本次输入/替换密钥时写入；原空且未输入保持省略，
              // 避免把界面用于展示/探测的目录首选环境引用名当成用户配置写回。
              const bool had_key_env = existing_provider != nullptr && !existing_provider->api_key_env.empty();
              const std::string env_ref =
                  !d.key_ref.empty() ? d.key_ref : catalogApiKeyEnvRef(pid);
              if (d.clear_saved_key) {
                if (!env_ref.empty()) ctrl->unsetCredentialRef(env_ref);
                prof.api_key_env = had_key_env ? existing_provider->api_key_env : std::string{};
              } else if (!key_val.empty()) {
                prof.api_key_env = env_ref;
                if (!prof.api_key_env.empty()) ctrl->saveCredentialRef(prof.api_key_env, key_val);
              } else if (had_key_env) {
                prof.api_key_env = existing_provider->api_key_env;
              }
            } else {
              // 无密钥自定义提供商留空 api_key_env，不误显红点
              const bool custom_keyless = key_val.empty() &&
                                          (is_create_mode || d.clear_saved_key ||
                                           !ctrl->describeCredentialRef(d.key_ref).configured);
              if (custom_keyless) {
                if (d.clear_saved_key && !d.key_ref.empty()) ctrl->unsetCredentialRef(d.key_ref);
                prof.api_key_env.clear();
              } else {
                prof.api_key_env = d.key_ref.empty() ? deriveKeyRefFromRoute(pid) : d.key_ref;
                if (d.clear_saved_key) ctrl->unsetCredentialRef(prof.api_key_env);
                else if (!key_val.empty()) ctrl->saveCredentialRef(prof.api_key_env, key_val);
              }
            }
            prof.retry_policy = std::move(rp_cfg);
            prof.is_catalog = !is_custom_declared;
            prof.models_overridden = is_custom_declared ? true : d.models_overridden;
            prof.models = std::move(d.models);
            // 目录路由空 models 等同省略继承目录；保存层归一，避免把 models: [] 写回配置。
            if (!is_custom_declared && prof.models.empty()) prof.models_overridden = false;
            // 设置页 UI 不编辑高级路由字段：保存时从现有配置原样带过，避免被整条覆盖丢失；
            // 用户手工改写模型目录后不再保留 modelOverrides（运行期只对目录默认模型应用覆盖）。
            for (const auto& existing : ctrl->config().custom_providers) {
              if (existing.provider_id != pid) continue;
              if (!is_custom_declared) prof.api_explicit = existing.api_explicit;
              prof.headers = existing.headers;
              if (!prof.models_overridden) prof.model_overrides = existing.model_overrides;
              prof.thinking_budgets = existing.thinking_budgets;
              prof.cache_retention = existing.cache_retention;
              prof.transport = existing.transport;
              prof.timeout_ms = existing.timeout_ms;
              break;
            }
            // 严格写入：modelOverrides 只能指向目录仍提供的模型；失效的覆盖需先从 cordis.patch.yml 移除。
            if (!is_custom_declared && !prof.models_overridden) {
              if (const auto* llm_spec = llm::findBuiltinProviderSpec(pid); llm_spec != nullptr) {
                for (const auto& [override_id, ignored] : prof.model_overrides) {
                  const std::string override_error = llm::modelOverrideCatalogError(*llm_spec, override_id);
                  if (!override_error.empty()) {
                    d.error_msg = utf::utf8ToWide(override_error);
                    draft_st.set(std::move(d));
                    return;
                  }
                }
              }
            }
            // 目录路由未自定义时保持“省略即继承目录”：不把展开的 models / 默认 baseURL 写回 YAML。
            if (!is_custom_declared) {
              if (!prof.models_overridden) prof.models.clear();
              if (const auto* llm_spec = llm::findBuiltinProviderSpec(pid);
                  llm_spec != nullptr && prof.base_url == llm_spec->default_base_url) {
                prof.base_url.clear();
              }
            }

            ctrl->addOrUpdateCustomProvider(prof);
            saved_banner.set(std::wstring(ctrl->tr(L"已保存 ", L"Saved ")) + utf::utf8ToWide(prof.display_name) +
                             std::wstring(ctrl->tr(L"。", L".")));
            if (on_close_override) on_close_override();
            else open_editor_id.set("");
          });
    });
  });
}

}  // namespace dsh::ui
