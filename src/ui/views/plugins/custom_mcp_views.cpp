#include "ui/views/plugins/custom_mcp_views.h"

#include "base/utf.h"
#include "compat/mcp_server_validation.h"
#include "el/widgets/interaction.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/connector_account_view.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/views/plugins/risk_confirm_modal.h"
#include "ui/widgets/dsh_segmented_slider.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= static_cast<uint64_t>(c); h *= 1099511628211ULL; }
  return h;
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

void renderMcpText(std::wstring_view text, float size, float line_h, int weight,
                   el::TokenId color_tok, el::Modifier mod = {}, bool single_line = false) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.lineHeight = line_h;
  f.weight = weight;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  tp.wrap = !single_line;
  if (single_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

// 统一按钮渲染器（支持 5 种语义色并直接返回 NodeRef 供删除确认弹窗自动聚焦）
enum class McpBtnTone : uint8_t { Primary, Outline, Ghost, DangerOutline, DangerPrimary };

struct McpBtnVisual : el::VisualBase {
  el::Color rest_bg{0u}, hover_bg{0u}, active_bg{0u}, border_col{0u};
  float border_w = 0.f, radius = 12.f;
};

void drawMcpBtn(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const McpBtnVisual*>(vp);
  el::Color fill = v.rest_bg.mix(v.hover_bg, std::clamp(v.hoverT, 0.f, 1.f));
  if (v.activeT > 0.01f && v.active_bg.a() > 0) fill = fill.mix(v.active_bg, std::clamp(v.activeT, 0.f, 1.f));
  if (fill.a() > 0) cv.fillRoundRect(v.bounds, v.radius, fill);
  if (v.border_w > 0.f && v.border_col.a() > 0) cv.strokeRoundRect(v.bounds, v.radius, v.border_col, v.border_w);
}

el::NodeRef renderMcpBtn(const DshPalette& pal, std::wstring_view label, McpBtnTone tone,
                         float height, float pad_x, float fixed_w, bool disabled,
                         std::optional<DshIcon> icon, std::function<void()> on_click) {
  auto vis = std::make_shared<McpBtnVisual>();
  el::Color icon_col = pal.text_primary;
  el::TokenId fg_tok = el::Tk::kColorTextPrimary;
  int weight = 400;
  if (tone == McpBtnTone::Primary) {
    vis->rest_bg = pal.btn_primary_fill; vis->hover_bg = pal.btn_primary_hover;
    vis->active_bg = pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f);
    fg_tok = el::Tk::kColorBgPage; icon_col = pal.btn_primary_fg; weight = 500;
  } else if (tone == McpBtnTone::DangerPrimary) {
    vis->rest_bg = pal.danger; vis->hover_bg = pal.danger.withAlpha(0.88f);
    vis->active_bg = pal.danger.withAlpha(0.78f); icon_col = el::Color(0xFFFFFFFFu); weight = 500;
  } else if (tone == McpBtnTone::DangerOutline) {
    vis->hover_bg = pal.danger.withAlpha(0.08f); vis->active_bg = pal.danger.withAlpha(0.14f);
    vis->border_col = pal.danger.withAlpha(0.30f); vis->border_w = 0.5f;
    fg_tok = el::Tk::kColorDanger; icon_col = pal.danger;
  } else {
    vis->hover_bg = pal.bg_hover; vis->active_bg = pal.bg_active;
    if (tone == McpBtnTone::Outline) { vis->border_col = pal.border_card; vis->border_w = 0.5f; }
    else icon_col = pal.text_secondary;
  }
  if (disabled) vis->hover_bg = vis->rest_bg;
  vis->radius = (height <= 28.f) ? 8.f : 12.f;

  el::Modifier mod = el::Mod().fixedHeight(height).padding(pad_x, 0.f).gapSize(6.f).radius(vis->radius)
                         .opacity(disabled ? 0.4f : 1.f).alignItems(el::Align::Center)
                         .justifyContent(el::Justify::Center)
                         .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand);
  if (fixed_w > 0.f) mod.fixedWidth(fixed_w);

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Button;
  spec.layout = el::LayoutKind::Row;
  spec.visual = std::move(vis);
  spec.draw = &drawMcpBtn;
  spec.interactionPaint = disabled ? el::InteractionPaintPolicy::None : el::InteractionPaintPolicy::Animated;
  spec.hitTestable = true;
  spec.focusable = !disabled;
  spec.onEvent = disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click));

  return el::Emit(spec, std::move(mod), [&]() {
    if (icon.has_value()) renderDshIcon(*icon, 14.f, icon_col);
    if (label.empty()) return;
    const float fs = (height <= 28.f) ? 12.f : 14.f;
    const float lh = (height <= 28.f) ? 18.f : 22.f;
    if (tone == McpBtnTone::DangerPrimary) {
      el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
      f.size = fs; f.lineHeight = lh; f.weight = weight;
      const std::wstring w(label);
      el::ui::PaintBoxProps pb;
      pb.measure = [w, f](const el::Constraints&) -> el::Size {
        return {std::ceil(el::shaper().measure(w, f, el::kInfinity, false).width), f.lineHeight};
      };
      pb.paint = [w, f](el::Canvas& cv, const el::Rect& r) {
        el::paintText(cv, w, f, r, el::Color(0xFFFFFFFFu), el::Align::Center, false, true);
      };
      el::ui::PaintBox(pb);
    } else {
      renderMcpText(label, fs, lh, weight, fg_tok, {}, true);
    }
  });
}

void renderCustomFailureNotice(const std::shared_ptr<AppController>& ctrl,
                               const std::shared_ptr<ConnectorsController>& conn, const DshPalette& pal) {
  if (!conn || !conn->customServerFailure().has_value()) return;
  const auto& f = *conn->customServerFailure();
  const std::wstring msg =
      f.is_conflict
          ? std::wstring(ctrl->tr(L"配置已在别处被修改，已重新读取，请再试一次。",
                                  L"The configuration changed elsewhere and was read again. Try again."))
          : (ctrl->isEnglish() ? (L"The change didn’t go through: " + utf::utf8ToWide(f.message))
                               : (L"操作未完成：" + utf::utf8ToWide(f.message)));
  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
    renderMcpText(msg, 13.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().growWeight(1.f));
    (void)renderMcpBtn(pal, ctrl->tr(L"关闭", L"Close"), McpBtnTone::Ghost, 28.f, 10.f, 0.f, false,
                       std::nullopt, [conn]() { conn->dismissCustomServerFailure(); });
  });
}

// 渲染「连接器」返回面包屑（旋转 90° ChevronDown + 文案，点击静默丢弃草稿返回）
void renderCustomDetailBreadcrumb(std::wstring_view label, const DshPalette& pal, std::function<void()> on_back) {
  el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod().padding(6.f, 4.f).gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
        el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
        el::ui::makeActivatableHandler(std::move(on_back)),
        [&]() {
          el::ui::Box(el::Mod().fixedWidth(14.f).fixedHeight(14.f).alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center).rotate(90.f),
                      [&]() { renderDshIcon(DshIcon::ChevronDown, 14.f, pal.text_tertiary); });
          renderMcpText(label, 12.5f, 18.f, 400, el::Tk::kColorTextPlaceholder, {}, true);
        },
        pal.bg_active, true);
  });
}

std::wstring resolveRuntimeFailureText(const std::shared_ptr<AppController>& ctrl,
                                       const std::shared_ptr<ConnectorsController>& conn,
                                       const compat::McpServerConfig& row) {
  if (row.disabled || row.uneditable || !conn) return {};
  const auto rt = conn->findMcpRuntimeSnapshot(row.name);
  if (!rt.has_value() ||
      (rt->state != plugin::McpServerState::Failed && rt->state != plugin::McpServerState::WaitingCredentials)) {
    return {};
  }
  const std::wstring err = !rt->last_error.empty()
                               ? utf::utf8ToWide(rt->last_error)
                               : std::wstring(ctrl->tr(L"缺少必需凭据或连接异常", L"Missing credentials or connection failed"));
  return ctrl->isEnglish() ? (L"Couldn’t start: " + err) : (L"启动失败：" + err);
}

// 全字段精确比对草稿是否发生修改（控制「测试连接」按钮禁用态与外部变更静默刷新策略）
bool draftRowsEqual(const std::vector<compat::McpDraftRow>& a, const std::vector<compat::McpDraftRow>& b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].key != b[i].key || a[i].value != b[i].value || a[i].secret != b[i].secret || a[i].ref != b[i].ref) return false;
  }
  return true;
}

bool draftsEqual(const compat::McpServerDraft& a, const compat::McpServerDraft& b) noexcept {
  return a.name == b.name && a.transport == b.transport && a.command == b.command && a.args == b.args &&
         a.cwd == b.cwd && a.url == b.url && a.auth == b.auth && a.token == b.token &&
         a.token_ref == b.token_ref && a.oauth_client_id == b.oauth_client_id &&
         a.oauth_scope == b.oauth_scope && a.oauth_credential_key == b.oauth_credential_key &&
         draftRowsEqual(a.env, b.env) && draftRowsEqual(a.headers, b.headers);
}

// 11 条自定义 MCP 草稿校验错误码数据驱动映射（与原版 locales.ts 逐条对齐）
std::wstring_view localizeProblemCode(const std::shared_ptr<AppController>& ctrl, std::string_view code) noexcept {
  struct Copy { std::string_view code; const wchar_t* zh; const wchar_t* en; };
  static constexpr std::array<Copy, 11> kTable = {{
      {"name-invalid", L"名称只能包含字母、数字、- 和 _，最多 32 个字符。", L"Use letters, digits, - and _ only, up to 32 characters."},
      {"name-taken", L"已有同名的服务器，或名称只在大小写、- 和 _ 上不同的服务器。", L"A server with this name, or one that differs only in case, - or _, already exists."},
      {"url-invalid", L"请填写 http 或 https 地址。", L"Enter an http or https address."},
      {"command-missing", L"请填写命令。", L"Enter a command."},
      {"token-missing", L"请填写令牌。", L"Enter a token."},
      {"row-key-missing", L"每一行都要填写名称。", L"Every row needs a name."},
      {"row-key-reserved", L"名称不能是 __jsExpr。", L"A row can’t be named __jsExpr."},
      {"row-key-duplicate", L"名称不能重复；只在大小写、- 和 _ 上不同的名称也算重复，改过名的密钥行仍占用原名称。", L"Names must be unique; names that differ only in case, - or _ count as the same, and a renamed secret row still counts under its old name."},
      {"row-secret-missing", L"标为密钥的行需要填写值。", L"A row marked as secret needs a value."},
      {"authorization-header", L"使用 Bearer 令牌或 OAuth 时，不能再单独添加 Authorization 请求头。", L"With a bearer token or OAuth, don’t add a separate Authorization header."},
      {"name-oauth", L"使用 OAuth 时，名称只能包含小写字母、数字和 -，并以字母开头。", L"With OAuth, the name can contain only lowercase letters, digits, and -, and must start with a letter."},
  }};
  for (const auto& item : kTable) {
    if (item.code == code) return ctrl->tr(item.zh, item.en);
  }
  return ctrl->tr(L"配置存在无效项。", L"Invalid configuration.");
}

std::wstring formatProbeStatusText(const std::shared_ptr<AppController>& ctrl, const CustomMcpProbeUiState& p) {
  const bool en = ctrl->isEnglish();
  if (p.status == CustomMcpProbeUiState::Status::Running) return std::wstring(ctrl->tr(L"正在测试…", L"Testing…"));
  if (p.status == CustomMcpProbeUiState::Status::Passed) {
    const std::wstring cnt = std::to_wstring(p.tool_count) + (p.truncated ? L"+" : L"");
    return en ? (L"Connected, " + cnt + L" tools") : (L"连接成功，共 " + cnt + L" 个工具");
  }
  if (p.status == CustomMcpProbeUiState::Status::Failed) {
    return en ? (L"Test failed: " + utf::utf8ToWide(p.message)) : (L"测试失败：" + utf::utf8ToWide(p.message));
  }
  return {};
}

// 统一发射 stdio 本地命令风险二次确认弹窗（正文仅展示 trim(command)）
void emitStdioRiskModal(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, bool open, bool busy,
                        bool enable_mode, std::string_view raw_cmd,
                        std::function<void()> on_cancel, std::function<void()> on_confirm) {
  const bool en = ctrl->isEnglish();
  const std::wstring cmd = open ? utf::utf8ToWide(trimAscii(raw_cmd)) : std::wstring{};
  RiskConfirmModalProps rp;
  rp.open = open;
  rp.busy = busy;
  rp.title = std::wstring(ctrl->tr(L"运行本地命令？", L"Run a local command?"));
  rp.body = enable_mode
                ? (en ? (L"After you enable it, DSH runs “" + cmd + L"” on this computer with your user permissions, outside the sandbox. Enable only commands you trust.")
                      : (L"启用后，DSH 会以你的用户权限在本机运行“" + cmd + L"”，不经过沙箱。只启用你信任的命令。"))
                : (en ? (L"After you save, DSH runs “" + cmd + L"” on this computer with your user permissions, outside the sandbox. Add only commands you trust.")
                      : (L"保存后，DSH 会以你的用户权限在本机运行“" + cmd + L"”，不经过沙箱。只添加你信任的命令。"));
  rp.acknowledge_label = std::wstring(ctrl->tr(L"我了解这个命令会以我的权限运行", L"I understand this command runs with my permissions"));
  rp.cancel_label = std::wstring(ctrl->tr(L"取消", L"Cancel"));
  rp.confirm_label = std::wstring(enable_mode ? ctrl->tr(L"启用并运行", L"Enable and run") : ctrl->tr(L"保存并运行", L"Save and run"));
  rp.on_cancel = std::move(on_cancel);
  rp.on_confirm = std::move(on_confirm);
  renderRiskConfirmModal(rp, pal);
}

// 页面存活心跳令牌：卸载时析构置 alive=false，自动终止 2.5s 外部变更轮询链
struct PatchPollToken {
  std::atomic<bool> alive{true};
  ~PatchPollToken() { alive.store(false, std::memory_order_release); }
};

void scheduleExternalPatchPoll(const std::weak_ptr<PatchPollToken>& weak_tok,
                               const std::weak_ptr<ConnectorsController>& weak_conn) {
  el::postDelayed(2.5, [weak_tok, weak_conn]() {
    auto tok = weak_tok.lock();
    if (!tok || !tok->alive.load(std::memory_order_acquire)) return;
    if (auto conn = weak_conn.lock()) {
      conn->checkExternalPatchReload();
      scheduleExternalPatchPoll(weak_tok, weak_conn);
    }
  });
}

struct CustomMcpFormState {
  bool initialized = false, show_validation = false, confirming_stdio = false;
  bool confirming_delete = false, delete_was_open = false, pending_conflict_resync = false;
  std::string baseline_revision;
  compat::McpServerDraft initial_draft, draft;
  uint64_t next_row_id = 1;
  std::vector<uint64_t> arg_keys, env_keys, header_keys;

  void syncStableKeys() {
    auto sync = [this](std::vector<uint64_t>& keys, size_t n) {
      if (keys.size() > n) keys.resize(n);
      while (keys.size() < n) keys.push_back(next_row_id++);
    };
    sync(arg_keys, draft.args.size());
    sync(env_keys, draft.env.size());
    sync(header_keys, draft.headers.size());
  }

  void loadFrom(compat::McpServerDraft d, std::string rev) {
    initial_draft = std::move(d);
    draft = initial_draft;
    baseline_revision = std::move(rev);
    syncStableKeys();
    initialized = true;
  }
};

template <typename Fn>
void mutateForm(const el::State<CustomMcpFormState>& st, Fn&& fn) {
  if (!st.valid()) return;
  fn(st.mutate());
  st.touch();
}

// 绑定单个字符串字段的标签输入框（密码框强制 showPassword = false，绝不暴露明文眼睛）
void renderDraftInputField(el::State<CustomMcpFormState> form_st, const compat::McpServerDraft& cur_draft,
                           std::wstring_view label, std::string compat::McpServerDraft::*member,
                           std::wstring_view placeholder = {}, bool disabled = false, bool password = false) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    renderMcpText(label, 13.f, 18.f, 400, el::Tk::kColorTextSecondary, {}, true);
    el::ui::InputProps ip;
    ip.value = utf::utf8ToWide(cur_draft.*member);
    ip.placeholder = placeholder;
    ip.disabled = disabled;
    ip.password = password;
    ip.showPassword = false;
    ip.onChange = [form_st, member](std::wstring v) mutable {
      mutateForm(form_st, [&](auto& s) { s.draft.*member = utf::wideToUtf8(v); });
    };
    el::ui::Input(ip, el::Mod().fillMaxWidth());
  });
}

void renderSegmentedField(const DshPalette& pal, el::State<CustomMcpFormState> form_st, std::wstring_view label,
                          const std::vector<SegmentedSliderItem>& items, std::string_view active,
                          std::string compat::McpServerDraft::*member) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Start), [&]() {
    renderMcpText(label, 13.f, 18.f, 400, el::Tk::kColorTextSecondary, {}, true);
    renderDshSegmentedSlider(SegmentedSliderPreset::Control, items, active, pal,
                             [form_st, member](const std::string& next) mutable {
                               mutateForm(form_st, [&](auto& s) { s.draft.*member = next; });
                             });
  });
}

void renderDashedAddRowBtn(const DshPalette& pal, std::wstring_view label, std::function<void()> on_add) {
  renderDashedSlotBox(pal, 12.f, 32.f, std::move(on_add), [&]() {
    el::ui::Row(el::Mod().gapSize(5.f).alignItems(el::Align::Center), [&]() {
      renderDshIcon(DshIcon::PlusThin, 13.f, pal.text_secondary);
      renderMcpText(label, 13.f, 20.f, 400, el::Tk::kColorTextPrimary, {}, true);
    });
  });
}

// 渲染动态参数列表（单调递增 stable_id Key，初始 0 行）
void renderArgsRowsSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                           el::State<CustomMcpFormState> form_st,
                           const std::vector<std::string>& args, const std::vector<uint64_t>& keys) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    renderMcpText(ctrl->tr(L"参数", L"Arguments"), 13.f, 18.f, 400, el::Tk::kColorTextSecondary, {}, true);
    for (size_t i = 0; i < args.size() && i < keys.size(); ++i) {
      el::ui::Key(keys[i] ^ 0x415247524F570000ULL, [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::InputProps ip;
          ip.value = utf::utf8ToWide(args[i]);
          ip.onChange = [form_st, i](std::wstring v) mutable {
            mutateForm(form_st, [&](auto& s) { if (i < s.draft.args.size()) s.draft.args[i] = utf::wideToUtf8(v); });
          };
          el::ui::Input(ip, el::Mod().growWeight(1.f));
          (void)renderMcpBtn(pal, L"×", McpBtnTone::Ghost, 28.f, 0.f, 28.f, false, std::nullopt,
                             [form_st, i]() mutable {
                               mutateForm(form_st, [&](auto& s) {
                                 if (i < s.draft.args.size()) s.draft.args.erase(s.draft.args.begin() + static_cast<ptrdiff_t>(i));
                                 if (i < s.arg_keys.size()) s.arg_keys.erase(s.arg_keys.begin() + static_cast<ptrdiff_t>(i));
                               });
                             });
        });
      });
    }
    renderDashedAddRowBtn(pal, ctrl->tr(L"添加参数", L"Add argument"), [form_st]() mutable {
      mutateForm(form_st, [](auto& s) { s.draft.args.emplace_back(); s.arg_keys.push_back(s.next_row_id++); });
    });
  });
}

// 渲染动态键值密文列表（统一复用至 env 与 headers：切换“作为密钥”立即清空明文与引用，密码框禁明文切换）
void renderKeyValueRowsSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                               el::State<CustomMcpFormState> form_st, bool is_env,
                               std::wstring_view section_label, std::wstring_view add_label,
                               const std::vector<compat::McpDraftRow>& rows, const std::vector<uint64_t>& keys) {
  const uint64_t salt = is_env ? 0x454E56524F570000ULL : 0x484452524F570000ULL;
  auto pickRows = [is_env](CustomMcpFormState& s) -> auto& { return is_env ? s.draft.env : s.draft.headers; };
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    renderMcpText(section_label, 13.f, 18.f, 400, el::Tk::kColorTextSecondary, {}, true);
    for (size_t i = 0; i < rows.size() && i < keys.size(); ++i) {
      const auto& row = rows[i];
      const bool stored = row.secret && row.ref.has_value() && !row.ref->empty();
      el::ui::Key(keys[i] ^ salt, [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::InputProps kp;
          kp.value = utf::utf8ToWide(row.key);
          kp.placeholder = ctrl->tr(L"名称", L"Name");
          kp.onChange = [form_st, pickRows, i](std::wstring v) mutable {
            mutateForm(form_st, [&](auto& s) { auto& vec = pickRows(s); if (i < vec.size()) vec[i].key = utf::wideToUtf8(v); });
          };
          el::ui::Input(kp, el::Mod().growWeight(1.f));

          el::ui::InputProps vp;
          vp.value = utf::utf8ToWide(row.value);
          vp.password = row.secret;
          vp.showPassword = false;
          vp.placeholder = stored ? ctrl->tr(L"已保存，留空则不变", L"Saved; leave empty to keep it")
                                  : ctrl->tr(L"值", L"Value");
          vp.onChange = [form_st, pickRows, i](std::wstring v) mutable {
            mutateForm(form_st, [&](auto& s) { auto& vec = pickRows(s); if (i < vec.size()) vec[i].value = utf::wideToUtf8(v); });
          };
          el::ui::Input(vp, el::Mod().growWeight(1.5f));

          renderMonochromeCheckbox(pal, ctrl->tr(L"作为密钥", L"Secret"), row.secret, false,
                                   [form_st, pickRows, i](bool next_secret) mutable {
                                     mutateForm(form_st, [&](auto& s) {
                                       auto& vec = pickRows(s);
                                       if (i < vec.size()) { vec[i].secret = next_secret; vec[i].value.clear(); vec[i].ref.reset(); }
                                     });
                                   });

          (void)renderMcpBtn(pal, L"×", McpBtnTone::Ghost, 28.f, 0.f, 28.f, false, std::nullopt,
                             [form_st, pickRows, is_env, i]() mutable {
                               mutateForm(form_st, [&](auto& s) {
                                 auto& vec = pickRows(s);
                                 auto& kvec = is_env ? s.env_keys : s.header_keys;
                                 if (i < vec.size()) vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                                 if (i < kvec.size()) kvec.erase(kvec.begin() + static_cast<ptrdiff_t>(i));
                               });
                             });
        });
      });
    }
    renderDashedAddRowBtn(pal, add_label, [form_st, pickRows, is_env]() mutable {
      mutateForm(form_st, [&](auto& s) {
        pickRows(s).push_back(compat::McpDraftRow{{}, {}, false, std::nullopt});
        (is_env ? s.env_keys : s.header_keys).push_back(s.next_row_id++);
      });
    });
  });
}

// 渲染自定义 MCP 表单字段与 11 项校验错误列表
void renderCustomMcpFormFields(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                               el::State<CustomMcpFormState> form_st, const CustomMcpFormState& cur,
                               bool is_new, const std::vector<compat::McpDraftProblem>& problems) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    renderDraftInputField(form_st, cur.draft, ctrl->tr(L"名称", L"Name"), &compat::McpServerDraft::name, {}, !is_new);
    const std::vector<SegmentedSliderItem> transport_items = {
        {"stdio", std::wstring(ctrl->tr(L"本地命令", L"Local command"))}, {"streamable-http", L"URL"}};
    renderSegmentedField(pal, form_st, ctrl->tr(L"连接方式", L"Connection"), transport_items,
                         cur.draft.transport, &compat::McpServerDraft::transport);

    if (cur.draft.transport == "stdio") {
      el::ui::Key(fnv1a64("mcp_fields:stdio"), [&]() {
        renderDraftInputField(form_st, cur.draft, ctrl->tr(L"启动命令", L"Launch command"), &compat::McpServerDraft::command);
        renderArgsRowsSection(ctrl, pal, form_st, cur.draft.args, cur.arg_keys);
        renderKeyValueRowsSection(ctrl, pal, form_st, true, ctrl->tr(L"环境变量", L"Environment variables"),
                                  ctrl->tr(L"添加环境变量", L"Add environment variable"), cur.draft.env, cur.env_keys);
        renderDraftInputField(form_st, cur.draft, ctrl->tr(L"工作目录（可选）", L"Working directory (optional)"),
                              &compat::McpServerDraft::cwd);
      });
    } else {
      el::ui::Key(fnv1a64("mcp_fields:http"), [&]() {
        renderDraftInputField(form_st, cur.draft, L"URL", &compat::McpServerDraft::url, L"https://");
        const std::vector<SegmentedSliderItem> auth_items = {
            {"none", std::wstring(ctrl->tr(L"无", L"None"))},
            {"token", std::wstring(ctrl->tr(L"Bearer 令牌", L"Bearer token"))}, {"oauth", L"OAuth"}};
        renderSegmentedField(pal, form_st, ctrl->tr(L"认证", L"Authentication"), auth_items,
                             cur.draft.auth, &compat::McpServerDraft::auth);

        if (cur.draft.auth == "token") {
          el::ui::Key(fnv1a64("mcp_auth:token"), [&]() {
            const bool stored = cur.draft.token_ref.has_value() && !cur.draft.token_ref->empty();
            renderDraftInputField(form_st, cur.draft, ctrl->tr(L"令牌", L"Token"), &compat::McpServerDraft::token,
                                  stored ? ctrl->tr(L"已保存，留空则不变", L"Saved; leave empty to keep it") : std::wstring_view{},
                                  false, true);
          });
        } else if (cur.draft.auth == "oauth") {
          el::ui::Key(fnv1a64("mcp_auth:oauth"), [&]() {
            renderDraftInputField(form_st, cur.draft, ctrl->tr(L"Client ID（可选）", L"Client ID (optional)"),
                                  &compat::McpServerDraft::oauth_client_id);
            renderDraftInputField(form_st, cur.draft, ctrl->tr(L"Scope（可选）", L"Scope (optional)"),
                                  &compat::McpServerDraft::oauth_scope);
          });
        }
        renderKeyValueRowsSection(ctrl, pal, form_st, false, ctrl->tr(L"请求头", L"Headers"),
                                  ctrl->tr(L"添加请求头", L"Add header"), cur.draft.headers, cur.header_keys);
      });
    }

    if (cur.show_validation && !problems.empty()) {
      el::ui::Column(el::Mod().fillMaxWidth().padding(4.f, 0.f, 0.f, 0.f).gapSize(4.f), [&]() {
        for (const auto& p : problems) {
          const std::wstring line = L"• " + std::wstring(localizeProblemCode(ctrl, p.code));
          renderMcpText(line, 13.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
        }
      });
    }
  });
}

// 渲染删除确认弹窗（ghost「取消」+ primary danger「删除」自动聚焦，退场动画期保留名称快照防塌缩）
void renderCustomMcpDeleteDialog(const std::shared_ptr<AppController>& ctrl,
                                 const std::shared_ptr<ConnectorsController>& conn,
                                 const DshPalette& pal, el::State<CustomMcpFormState> form_st,
                                 el::State<el::NodeRef> confirm_ref, bool open, const std::string& row_id,
                                 const std::string& server_name, const std::string& revision,
                                 const std::function<void()>& on_back) {
  auto cached_name = el::ui::UseState<std::string>(std::string{});
  if (open && !server_name.empty() && cached_name.peek() != server_name) {
    cached_name.mutate() = server_name;
  }

  const bool just_opened = open && !form_st.peek().delete_was_open;
  if (just_opened) form_st.mutate().delete_was_open = true;
  else if (!open && form_st.peek().delete_was_open) form_st.mutate().delete_was_open = false;

  const std::string& shown_name = open ? server_name : cached_name.peek();
  const bool has_content = open || !shown_name.empty();
  const std::wstring name_w = utf::utf8ToWide(shown_name);
  const std::wstring title =
      has_content ? (ctrl->isEnglish() ? (L"Delete " + name_w + L"?") : (L"删除 " + name_w + L"？")) : L"";
  el::ui::DialogProps dp;
  dp.title = title; dp.width = 400.f; dp.titleWeight = 500;
  dp.closeOnEsc = true; dp.closeOnClickModal = true; dp.showClose = true; dp.autoFocus = true;
  dp.onClose = [form_st]() mutable { mutateForm(form_st, [](auto& s) { s.confirming_delete = false; }); };

  el::ui::Dialog(
      dp,
      [&]() {
        if (!has_content) return;
        renderMcpText(ctrl->tr(L"将从配置中删除这个服务器，并删除为它保存的密钥和授权。",
                               L"This removes the server from the configuration and deletes the secrets and authorization saved for it."),
                      14.f, 22.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
      },
      open,
      [&]() {
        if (!has_content) return;
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          (void)renderMcpBtn(pal, ctrl->tr(L"取消", L"Cancel"), McpBtnTone::Ghost, 36.f, 14.f, 0.f, false, std::nullopt,
                             [form_st, open]() mutable {
                               if (!open) return;
                               mutateForm(form_st, [](auto& s) { s.confirming_delete = false; });
                             });
          confirm_ref.mutate() = renderMcpBtn(
              pal, ctrl->tr(L"删除", L"Delete"), McpBtnTone::DangerPrimary, 36.f, 14.f, 0.f, false, std::nullopt,
              [conn, form_st, on_back, row_id, revision, open]() mutable {
                if (!open) return;
                mutateForm(form_st, [](auto& s) { s.confirming_delete = false; });
                conn->removeCustomServerAsync(row_id, revision, [form_st, on_back](Result<plugin::ConnectorsSnapshot> res) {
                  if (res && form_st.valid() && on_back) on_back();
                });
              });
        });
      });

  if (just_opened) {
    el::postDelayed(0.0, [confirm_ref]() {
      if (confirm_ref.valid() && confirm_ref.peek().valid()) el::requestFocus(confirm_ref.peek(), false);
    });
  }
}

compat::McpServerDraft prepareDraftForSave(compat::McpServerDraft draft) {
  std::vector<std::string> cleaned;
  cleaned.reserve(draft.args.size());
  for (const auto& a : draft.args) {
    if (std::string t = trimAscii(a); !t.empty()) cleaned.push_back(std::move(t));
  }
  draft.args = std::move(cleaned);
  return draft;
}

}  // namespace

void renderCustomMcpServerListSection(const std::shared_ptr<AppController>& ctrl,
                                      const std::shared_ptr<ConnectorsController>& conn,
                                      const DshPalette& pal,
                                      std::function<void(const std::string& row_id)> on_open_detail) {
  if (!ctrl || !conn) return;
  const bool en = ctrl->isEnglish();

  el::ui::Key(fnv1a64("custom_mcp_list_section"), [&]() {
    auto pending_stdio = el::ui::UseState<std::optional<compat::McpServerConfig>>(std::nullopt);
    const auto snap = conn->cachedSnapshot();

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
      renderMcpText(ctrl->tr(L"自定义 MCP 服务器", L"Custom MCP servers"), 14.f, 20.f, 500,
                    el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), true);
      renderCustomFailureNotice(ctrl, conn, pal);

      if (snap.rows.empty()) {
        renderMcpText(ctrl->tr(L"还没有自定义服务器。", L"No custom servers yet."), 13.f, 18.f, 400,
                      el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
      } else {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
          for (const auto& row : snap.rows) {
            const std::string row_key = !row.cordis_row_id.empty() ? row.cordis_row_id : row.name;
            const std::wstring name_w = utf::utf8ToWide(!row.name.empty() ? row.name : row_key);
            const std::wstring summary_w =
                row.uneditable ? std::wstring(ctrl->tr(L"无法识别的条目", L"Unrecognized entry"))
                               : utf::utf8ToWide(row.transport == "stdio" ? row.command : row.url);
            const std::wstring fail_w = resolveRuntimeFailureText(ctrl, conn, row);
            const bool row_busy = conn->isCustomServerBusy(row.cordis_row_id);

            el::ui::Key(fnv1a64("custom_mcp_row:" + row_key), [&]() {
              // 对齐 §7.5：非整行可点、无 hover 背景
              el::ui::Row(el::Mod().fillMaxWidth().padding(8.f, 8.f).gapSize(14.f)
                              .alignItems(el::Align::Center),
                          [&]() {
                            renderPluginArtworkTile("__custom_mcp__", "", pal, 48.f, 36.f, 16.f);

                            el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                              renderMcpText(name_w, 14.f, 20.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), true);
                              renderMcpText(summary_w, 13.f, 18.f, 400, el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth(), true);
                              if (!fail_w.empty()) renderMcpText(fail_w, 13.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
                            });

                            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                              if (!row.uneditable && !row.disabled && row.auth_mode == "oauth") {
                                if (auto acct = conn->findAccountByKey("mcp:" + row.name)) {
                                  renderConnectorAccountCompactStatus(*acct, en, pal);
                                }
                              }
                              const DshRichTooltipOpts tip{.placement = el::Placement::BelowCenter, .delay_ms = 300, .disabled = row.uneditable};
                              renderDshRichTooltip(ctrl->tr(L"设置", L"Settings"), tip, [&]() {
                                (void)renderMcpBtn(pal, {}, McpBtnTone::Ghost, 28.f, 0.f, 28.f, row.uneditable,
                                                   DshIcon::SettingsGear,
                                                   [on_open_detail, rid = row.cordis_row_id]() { if (on_open_detail) on_open_detail(rid); });
                              });
                              renderMonochromeSwitch(
                                  pal, !row.disabled, row.uneditable || row_busy,
                                  [conn, pending_stdio, row_copy = row, rev = snap.revision](bool next_on) mutable {
                                    if (next_on && row_copy.transport == "stdio") { pending_stdio.set(std::move(row_copy)); return; }
                                    conn->setCustomServerEnabledAsync(row_copy.cordis_row_id, next_on, rev);
                                  });
                            });
                          });
            });
          }
        });
      }

      const auto pending = pending_stdio.get();
      emitStdioRiskModal(
          ctrl, pal, pending.has_value(),
          pending.has_value() && conn->isCustomServerBusy(pending->cordis_row_id), true,
          pending.has_value() ? std::string_view(pending->command) : std::string_view{},
          [pending_stdio]() mutable { pending_stdio.set(std::nullopt); },
          [conn, pending_stdio, rev = snap.revision]() mutable {
            const auto cur = pending_stdio.peek();
            pending_stdio.set(std::nullopt);
            if (cur.has_value()) conn->setCustomServerEnabledAsync(cur->cordis_row_id, true, rev);
          });
    });
  });
}

void renderCustomMcpServerDetailPage(const std::shared_ptr<AppController>& ctrl,
                                     const std::shared_ptr<ConnectorsController>& conn,
                                     const std::string& row_id_or_empty,
                                     const DshPalette& pal,
                                     std::function<void()> on_back) {
  if (!ctrl || !conn) return;
  const bool en = ctrl->isEnglish();
  const bool is_new = row_id_or_empty.empty();

  el::ui::Key(fnv1a64("custom_mcp_detail:" + row_id_or_empty), [&]() {
    // 打开期间维持 2.5s 轻量心跳检测外部 cordis.patch.yml 变更，卸载自动停链
    (void)el::ui::UseMemo<std::shared_ptr<PatchPollToken>>(1u, [conn]() {
      auto tok = std::make_shared<PatchPollToken>();
      conn->checkExternalPatchReload();
      scheduleExternalPatchPoll(tok, conn);
      return tok;
    });

    auto form_st = el::ui::UseState<CustomMcpFormState>(CustomMcpFormState{});
    auto detail_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto probe_slot_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto delete_confirm_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});

    const auto snap = conn->cachedSnapshot();
    const compat::McpServerConfig* found = nullptr;
    if (!is_new) {
      for (const auto& row : snap.rows) {
        if (row.cordis_row_id == row_id_or_empty) { found = &row; break; }
      }
    }

    // 外部删除或变不可编辑时整页切换为内联告警 custom.gone
    if (!is_new && (found == nullptr || found->uneditable)) {
      el::ui::Key(fnv1a64("mcp_detail:gone"), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(20.f), [&]() {
          renderCustomDetailBreadcrumb(ctrl->tr(L"连接器", L"Connectors"), pal, on_back);
          renderCustomFailureNotice(ctrl, conn, pal);
          el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 12.f, 0.f, 0.f).gapSize(12.f).alignItems(el::Align::Start),
                         [&]() {
                           renderMcpText(ctrl->tr(L"这个服务器已在别处被删除，或已无法在这里编辑",
                                                  L"This server was removed or can no longer be edited here."),
                                         14.f, 22.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
                           (void)renderMcpBtn(pal, ctrl->tr(L"返回", L"Back"), McpBtnTone::Outline,
                                              32.f, 14.f, 0.f, false, std::nullopt, on_back);
                         });
        });
      });
      return;
    }

    // 首次初始化与外部 revision 同步（干净基线静默刷新；脏草稿首次冲突后吸收最新 revision 以支持重试提交）
    {
      auto& st = form_st.mutate();
      if (!st.initialized) {
        st.loadFrom(is_new ? compat::makeEmptyMcpServerDraft() : compat::draftFromMcpServerConfig(*found), snap.revision);
      } else if (!is_new && snap.revision != st.baseline_revision) {
        if (draftsEqual(st.draft, st.initial_draft)) {
          st.loadFrom(compat::draftFromMcpServerConfig(*found), snap.revision);
          st.pending_conflict_resync = false;
        } else if (st.pending_conflict_resync) {
          st.baseline_revision = snap.revision;
          st.pending_conflict_resync = false;
        }
      }
    }

    const CustomMcpFormState cur = form_st.get();
    const bool changed = !draftsEqual(cur.draft, cur.initial_draft);
    const bool saving = conn->isCustomServerSaving();
    const bool is_running_row = !is_new && found != nullptr && !found->disabled;

    std::vector<std::string> existing_names;
    for (const auto& r : snap.rows) {
      if ((is_new || r.cordis_row_id != row_id_or_empty) && !r.name.empty()) existing_names.push_back(r.name);
    }
    const auto problems = compat::validateMcpServerDraft(cur.draft, existing_names, plugin::officialConnectorReservedMcpNames());

    const CustomMcpProbeUiState* probe = is_running_row ? conn->findProbeState(found->name) : nullptr;
    const bool probing = probe != nullptr && probe->status == CustomMcpProbeUiState::Status::Running;
    const std::wstring probe_text =
        (probe != nullptr && probe->status != CustomMcpProbeUiState::Status::Idle) ? formatProbeStatusText(ctrl, *probe) : L"";

    el::Rect dr{};
    const float fallback_w = std::min(640.f, std::max(320.f, resolveCenterPaneWidth(ctrl) - 96.f));
    const float footer_w = (detail_ref.peek().valid() && el::nodeWindowRect(detail_ref.peek(), &dr) && dr.w > 1.f) ? dr.w : fallback_w;
    const bool compact_footer = (footer_w < 600.f);

    const std::string expected_rev = is_new ? snap.revision : cur.baseline_revision;
    auto doSaveNow = [conn, form_st, on_back, expected_rev, is_new, row_id_or_empty](compat::McpServerDraft d) mutable {
      conn->saveCustomServerAsync(
          prepareDraftForSave(std::move(d)), expected_rev,
          is_new ? std::nullopt : std::optional<std::string>(row_id_or_empty),
          [conn, form_st, on_back, expected_rev](Result<plugin::ConnectorsSnapshot> res) mutable {
            if (res) {
              if (form_st.valid() && on_back) on_back();
              return;
            }
            // 发生 revision 冲突时同步推进基线版本号（若异步重读尚未返回则置待同步标志），避免再次保存陷入冲突循环
            if (res.error().code == "CONFLICT" && form_st.valid()) {
              mutateForm(form_st, [&](auto& s) {
                const std::string latest = conn->cachedSnapshot().revision;
                if (!latest.empty() && latest != expected_rev) {
                  s.baseline_revision = latest;
                  s.pending_conflict_resync = false;
                } else {
                  s.pending_conflict_resync = true;
                }
              });
            }
          });
    };

    const std::wstring page_title =
        is_new ? std::wstring(ctrl->tr(L"添加 MCP 服务器", L"Add an MCP server"))
               : (en ? (L"Edit " + utf::utf8ToWide(cur.initial_draft.name)) : (L"编辑 " + utf::utf8ToWide(cur.initial_draft.name)));

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(32.f), [&]() {
      renderCustomDetailBreadcrumb(ctrl->tr(L"连接器", L"Connectors"), pal, on_back);

      el::Modifier detail_mod = el::Mod().fillMaxWidth().gapSize(16.f);
      detail_mod.set |= el::kModMaxWidth;
      detail_mod.maxWidth = 640.f;

      detail_ref.mutate() = el::ui::Column(detail_mod, [&]() {
        renderCustomFailureNotice(ctrl, conn, pal);
        renderMcpText(page_title, 16.f, 24.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());

        if (!is_new && found != nullptr) {
          if (const std::wstring fail_w = resolveRuntimeFailureText(ctrl, conn, *found); !fail_w.empty()) {
            renderMcpText(fail_w, 12.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
          }
        }
        // 运行中自定义 OAuth MCP 服务器展示账号管理区块（对齐原版 ServerDetail.tsx）
        if (is_running_row && found->auth_mode == "oauth") {
          if (auto acct = conn->findAccountByKey("mcp:" + found->name)) renderConnectorAccountSection(ctrl, conn, *acct, pal);
        }

        renderCustomMcpFormFields(ctrl, pal, form_st, cur, is_new, problems);

        // 单行底栏：顶缘 0.5px 分割线、左删除按钮、右截断探测文本 + 测试连接 + 保存
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_card));
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
            if (!is_new && found != nullptr && !found->inherited) {
              const DshRichTooltipOpts del_tip{.placement = el::Placement::AboveCenter, .delay_ms = 500, .disabled = !compact_footer};
              renderDshRichTooltip(ctrl->tr(L"删除", L"Delete"), del_tip, [&]() {
                (void)renderMcpBtn(pal, compact_footer ? std::wstring_view{} : ctrl->tr(L"删除", L"Delete"),
                                   McpBtnTone::DangerOutline, 36.f, compact_footer ? 0.f : 14.f, compact_footer ? 36.f : 0.f,
                                   saving, DshIcon::Trash,
                                   [form_st]() mutable { mutateForm(form_st, [](auto& s) { s.confirming_delete = true; }); });
              });
            }

            probe_slot_ref.mutate() = el::ui::Row(
                el::Mod().growWeight(1.f).justifyContent(el::Justify::End).alignItems(el::Align::Center), [&]() {
                  if (probe_text.empty()) return;
                  el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                  pf.size = 12.f; pf.lineHeight = 18.f;
                  el::Rect sr{};
                  const float avail_w = (probe_slot_ref.peek().valid() && el::nodeWindowRect(probe_slot_ref.peek(), &sr) && sr.w > 1.f)
                                            ? sr.w : std::max(80.f, footer_w - 280.f);
                  const bool probe_clipped =
                      el::measureText(probe_text, pf, 100000.f, false).w > avail_w + 1.f;
                  const DshRichTooltipOpts ptip{.placement = el::Placement::AboveCenter, .delay_ms = 200, .max_width = 320.f,
                                                .open_on_click = true, .only_when_clipped = true, .clipped_text = probe_text,
                                                .clipped_font = pf, .clip_container_w = avail_w};
                  renderDshRichTooltip(probe_text, ptip, [&]() {
                    renderMcpText(probe_text, 12.f, 18.f, 400, el::Tk::kColorTextPlaceholder,
                                  el::Mod().cursorShape(probe_clipped ? el::CursorShape::Hand : el::CursorShape::Arrow), true);
                  });
                });

            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              if (is_running_row) {
                const std::wstring_view lbl = compact_footer ? ctrl->tr(L"测试连接", L"Test") : ctrl->tr(L"测试连接", L"Test connection");
                (void)renderMcpBtn(pal, lbl, McpBtnTone::Outline, 36.f, 14.f, 0.f, changed || probing, std::nullopt,
                                   [conn, rid = found->cordis_row_id, sname = found->name]() { conn->probeCustomServerAsync(rid, sname); });
              }
              (void)renderMcpBtn(
                  pal, ctrl->tr(L"保存", L"Save"), McpBtnTone::Primary, 36.f, 14.f, 0.f, saving, std::nullopt,
                  [form_st, valid = problems.empty(), is_new, is_running_row, doSaveNow]() mutable {
                    mutateForm(form_st, [](auto& s) { s.show_validation = true; });
                    if (!valid) return;
                    const auto draft_copy = form_st.peek().draft;
                    if (draft_copy.transport == "stdio" && (is_new || is_running_row)) {
                      mutateForm(form_st, [](auto& s) { s.confirming_stdio = true; });
                      return;
                    }
                    doSaveNow(draft_copy);
                  });
            });
          });
        });
      });

      // React 座位：连接器自定义 MCP 服务器详情槽位（无条目时不占位）
      ctrl->uiPluginHost().renderSeat(pal, "connectors.custom", 420.f);
    });

    emitStdioRiskModal(
        ctrl, pal, cur.confirming_stdio, saving, false, cur.draft.command,
        [form_st]() mutable { mutateForm(form_st, [](auto& s) { s.confirming_stdio = false; }); },
        [form_st, doSaveNow]() mutable {
          const auto draft_copy = form_st.peek().draft;
          mutateForm(form_st, [](auto& s) { s.confirming_stdio = false; });
          doSaveNow(draft_copy);
        });

    const bool del_open = !is_new && found != nullptr && !found->inherited && cur.confirming_delete;
    el::ui::Key(fnv1a64("mcp_detail:delete_dlg"), [&]() {
      renderCustomMcpDeleteDialog(ctrl, conn, pal, form_st, delete_confirm_ref, del_open,
                                  row_id_or_empty, cur.initial_draft.name, snap.revision, on_back);
    });
  });
}

}  // namespace dsh::ui
