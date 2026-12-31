#include "ui/views/plugins/mcp_import_modal.h"

#include "base/utf.h"
#include "compat/credential_template.h"
#include "el/widgets/interaction.h"
#include "plugin/builtins/connectors_service.h"
#include "proto/mcp_config_importer.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/plugins/risk_confirm_modal.h"
#include "ui/widgets/dsh_segmented_slider.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/localized_text.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

enum class ImportModalPhase : uint8_t { Scanning = 0, Failed = 1, Preview = 2, Done = 3 };
enum class ModalBtnVariant : uint8_t { Outline = 0, Primary = 1, GhostSm = 2 };

// 导入弹窗运行时状态（UI 线程独占，由 req_gen 丢弃过期异步回调）
struct McpImportModalState {
  ImportModalPhase phase = ImportModalPhase::Scanning;
  uint64_t req_gen = 0;
  proto::McpImportAllScan scan;
  bool stale = false;
  bool importing = false;
  bool last_reported_importing = false;
  bool risk_open = false;
  bool need_focus_done = false;
  std::string scan_error;
  std::string import_failure;
  std::optional<proto::McpImportSource> active_tab;
  std::unordered_set<std::string> picked_ids;
  std::vector<plugin::McpImportItemOutcome> results;

  void resetSession() {
    active_tab.reset();
    picked_ids.clear();
    results.clear();
    risk_open = false;
    need_focus_done = false;
  }
};

struct PreviewView {
  std::vector<const proto::McpImportPreviewItem*> importable;
  std::unordered_set<std::string> clashes;
  std::vector<const proto::McpImportPreviewItem*> picks;
  std::vector<std::string> stdio_commands;
};
struct ServerGroup { std::string project_scope; std::vector<const proto::McpImportPreviewItem*> items; };
struct RowTag { std::string key; std::wstring text; std::wstring hint; };
struct OutcomeVisual { SessionDotState dot = SessionDotState::Idle; el::Color color; std::wstring text; };
struct ModalButtonVisual : el::VisualBase {
  el::Color rest_bg{0u}, hover_bg{0u}, active_bg{0u}, border_col{0u};
  float border_w = 0.f, radius = 12.f;
};

std::string normalizedServerKey(std::string_view name) {
  return compat::makeMcpCredentialRef(name, "");
}

// 取目录路径末段名称（兼容 / 与 \，无分隔段时回退原路径）
std::string folderOfPath(std::string_view path) {
  size_t end = path.size();
  while (end > 0 && (path[end - 1] == '/' || path[end - 1] == '\\')) --end;
  if (end == 0) return std::string(path);
  size_t start = end;
  while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') --start;
  return std::string(path.substr(start, end - start));
}

template <typename Fn>
void forEachScannedItem(const proto::McpImportAllScan& scan, Fn&& fn) {
  const std::array<const proto::McpImportSourceScan*, 5> sources{
      &scan.codex, &scan.claude_code, &scan.kimi_code, &scan.zcode, &scan.antigravity};
  for (const proto::McpImportSourceScan* s : sources) {
    if (s->state == proto::McpImportFileState::Read) {
      for (const auto& item : s->items) fn(item);
    }
  }
}

// 默认勾选 4 条件：未阻断 + 用户级 + 未停用 + 归一化名未被前序选中项占用
std::unordered_set<std::string> computeDefaultPicks(const proto::McpImportAllScan& scan) {
  std::unordered_set<std::string> taken_names;
  std::unordered_set<std::string> picked;
  forEachScannedItem(scan, [&](const proto::McpImportPreviewItem& item) {
    if (!item.importable() || !item.project_scope.empty() || item.in_source_disabled) return;
    if (taken_names.insert(normalizedServerKey(item.name)).second) picked.insert(item.id);
  });
  return picked;
}

// 跨源归一化同名互斥：勾选任意项时自动取消全部来源中归一化同名的其余项
void togglePickItem(McpImportModalState& st, const proto::McpImportPreviewItem& item, bool checked) {
  if (st.importing || !item.importable()) return;
  if (!checked) { st.picked_ids.erase(item.id); return; }
  const std::string target_norm = normalizedServerKey(item.name);
  forEachScannedItem(st.scan, [&](const proto::McpImportPreviewItem& other) {
    if (other.importable() && normalizedServerKey(other.name) == target_norm) st.picked_ids.erase(other.id);
  });
  st.picked_ids.insert(item.id);
}

PreviewView buildPreviewView(const McpImportModalState& st) {
  PreviewView view;
  std::unordered_map<std::string, size_t> norm_counts;
  forEachScannedItem(st.scan, [&](const proto::McpImportPreviewItem& item) {
    if (!item.importable()) return;
    view.importable.push_back(&item);
    ++norm_counts[normalizedServerKey(item.name)];
  });
  for (const auto& [norm, cnt] : norm_counts) {
    if (cnt >= 2) view.clashes.insert(norm);
  }
  // 保留选中项全部 stdio 命令（不去重），确保多个同命令服务器触发复数风险提示文案
  for (const auto* item : view.importable) {
    if (!st.picked_ids.contains(item->id)) continue;
    view.picks.push_back(item);
    if (!item->stdio_command_line.empty()) {
      view.stdio_commands.push_back(item->stdio_command_line);
    }
  }
  return view;
}

std::vector<plugin::McpImportPick> collectImportPicks(const PreviewView& view) {
  std::vector<plugin::McpImportPick> out;
  out.reserve(view.picks.size());
  for (const auto* item : view.picks) out.push_back({item->id, item->hmac_digest});
  return out;
}

// 分组：用户级服务器排在最前，项目级按出现顺序以项目目录分组
std::vector<ServerGroup> groupSourceItems(const proto::McpImportSourceScan& source) {
  std::vector<ServerGroup> groups;
  ServerGroup user_group;
  std::unordered_map<std::string, size_t> project_idx;
  for (const auto& item : source.items) {
    if (item.project_scope.empty()) {
      user_group.items.push_back(&item);
    } else {
      auto [it, inserted] = project_idx.emplace(item.project_scope, groups.size());
      if (inserted) groups.push_back(ServerGroup{item.project_scope, {}});
      groups[it->second].items.push_back(&item);
    }
  }
  if (!user_group.items.empty()) groups.insert(groups.begin(), std::move(user_group));
  return groups;
}

proto::McpImportSource resolveShownSource(const McpImportModalState& st) noexcept {
  if (st.active_tab.has_value()) return *st.active_tab;
  const std::array<const proto::McpImportSourceScan*, 5> sources{
      &st.scan.codex, &st.scan.claude_code, &st.scan.kimi_code, &st.scan.zcode, &st.scan.antigravity};
  for (const auto* s : sources) {
    if (s->state == proto::McpImportFileState::Read && !s->items.empty()) {
      return s->source;
    }
  }
  return proto::McpImportSource::Codex;
}

std::wstring formatDraftProblem(std::string_view code) {
  struct ProblemCopy { std::string_view code; std::wstring_view zh; std::wstring_view en; };
  static constexpr std::array<ProblemCopy, 11> kProblems{{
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
  for (const auto& entry : kProblems) {
    if (entry.code == code) return trFormat(entry.zh, entry.en);
  }
  return utf::utf8ToWide(code);
}

std::wstring formatBlockReason(const proto::McpImportBlock& block) {
  const std::wstring detail = utf::utf8ToWide(block.detail);
  if (block.kind == "app-entry") return trFormat(L"由 Codex 应用提供，只能在 Codex 中运行", L"The Codex app provides this server, and it runs only in Codex.");
  if (block.kind == "template") return trFormat(L"含有 DSH 无法保留的 ${…} 表达式", L"It contains a ${…} expression that DSH can’t keep.");
  if (block.kind == "directory") return trFormat(L"所属的项目目录已不存在", L"Its project folder no longer exists.");
  if (block.kind == "transport") return trFormat(L"不支持 {detail} 连接方式", L"The {detail} connection type isn’t supported.", {{L"detail", detail}});
  if (block.kind == "environment") return trFormat(L"在环境 {detail} 中运行，而不是直接在这台电脑上运行", L"It runs in the environment {detail}, not directly on this computer.", {{L"detail", detail}});
  if (block.kind == "entry") return trFormat(L"配置项 {detail} 缺失或无法使用", L"The {detail} setting is missing or can’t be used.", {{L"detail", detail}});
  if (block.kind == "name-taken") return trFormat(L"名称与已有的服务器“{detail}”冲突", L"Its name conflicts with the existing server “{detail}”.", {{L"detail", detail}});
  if (block.kind == "draft") {
    std::wstring out = trFormat(L"DSH 不接受这项配置：", L"DSH doesn’t accept this configuration:");
    for (const auto& code : block.draft_problems) { out.push_back(L'\n'); out += formatDraftProblem(code); }
    return out;
  }
  return detail;
}

std::vector<RowTag> buildRowTags(const proto::McpImportPreviewItem& item, bool clash) {
  if (item.blocked.has_value()) {
    const std::wstring label = (item.blocked->kind == "name-taken")
                                   ? trFormat(L"名称冲突", L"Name taken")
                                   : trFormat(L"无法导入", L"Can’t import");
    return {{"blocked", label, formatBlockReason(*item.blocked)}};
  }
  std::vector<RowTag> tags;
  if (item.in_source_disabled) {
    tags.push_back({"disabled", trFormat(L"已停用", L"Disabled"),
                    trFormat(L"在原工具中已停用，导入后会启用", L"Disabled in its source tool. Importing enables it.")});
  }
  if (clash) {
    tags.push_back({"same-name", trFormat(L"同名", L"Same name"),
                    trFormat(L"有同名条目，只能导入其中一个", L"Another entry has the same name. Only one of them can be imported.")});
  }
  return tags;
}

OutcomeVisual formatOutcome(const plugin::McpImportItemOutcome& outcome, const DshPalette& pal) {
  switch (outcome.status) {
    case plugin::McpImportItemOutcomeStatus::Imported:
      return {SessionDotState::Done, pal.success, trFormat(L"已导入", L"Imported.")};
    case plugin::McpImportItemOutcomeStatus::Skipped:
      return {SessionDotState::Idle, pal.text_tertiary,
              trFormat(L"未导入：这个条目已变化，或已无法导入", L"Not imported: the entry changed or can no longer be imported.")};
    case plugin::McpImportItemOutcomeStatus::Failed: {
      const std::wstring msg = utf::utf8ToWide(outcome.message);
      return {SessionDotState::Error, pal.danger,
              trFormat(L"未完成：{message}", L"Didn’t finish: {message}", {{L"message", msg}})};
    }
  }
  return {SessionDotState::Idle, pal.text_tertiary, {}};
}

std::wstring formatFileStateMessage(const proto::McpImportSourceScan& source) {
  const std::wstring path = source.config_path.wstring();
  switch (source.state) {
    case proto::McpImportFileState::Missing:
      return trFormat(L"没有找到 {path}", L"Couldn’t find {path}.", {{L"path", path}});
    case proto::McpImportFileState::UnreadableAccess:
      return trFormat(L"无法读取 {path}", L"Couldn’t read {path}.", {{L"path", path}});
    case proto::McpImportFileState::UnreadableSyntax:
      return trFormat(L"无法解析 {path}", L"Couldn’t parse {path}.", {{L"path", path}});
    case proto::McpImportFileState::Read:
      if (source.held_count > 0) {
        return trFormat(L"这里的 MCP 服务器都已导入", L"Every MCP server here is already imported.");
      }
      return trFormat(L"没有 MCP 服务器", L"No MCP servers.");
  }
  return {};
}

void syncImportingState(McpImportModalState& st, bool next,
                        const std::function<void(bool)>& on_importing_changed, bool defer_notify = false) {
  st.importing = next;
  if (st.last_reported_importing == next) return;
  st.last_reported_importing = next;
  if (!on_importing_changed) return;
  if (defer_notify) el::postDelayed(0.0, [cb = on_importing_changed, next]() { cb(next); });
  else on_importing_changed(next);
}

// 同步嵌套本地命令风险确认弹窗状态到顶层控制器，确保 Ctrl+W 仅关顶层风险确认框而不误关导入弹窗
void syncRiskOpenToController(const std::shared_ptr<AppController>& ctrl,
                              const std::shared_ptr<McpImportModalState>& st,
                              bool risk_open) {
  if (!ctrl) return;
  if (risk_open) {
    std::weak_ptr<McpImportModalState> weak_st = st;
    std::weak_ptr<AppController> weak_ctrl = ctrl;
    ctrl->setMcpImportRiskOpen(true, [weak_st, weak_ctrl]() {
      if (auto s = weak_st.lock()) s->risk_open = false;
      if (auto c = weak_ctrl.lock()) c->requestRecompose();
    });
  } else {
    ctrl->setMcpImportRiskOpen(false);
  }
}

void startScanAsync(const std::shared_ptr<McpImportModalState>& st, const std::shared_ptr<AppController>& ctrl,
                    const std::shared_ptr<ConnectorsController>& conn, bool stale,
                    const std::function<void(bool)>& on_importing_changed) {
  const uint64_t gen = ++st->req_gen;
  st->phase = ImportModalPhase::Scanning;
  st->stale = stale;
  st->risk_open = false;
  syncRiskOpenToController(ctrl, st, false);
  st->need_focus_done = false;
  st->scan_error.clear();
  st->import_failure.clear();
  syncImportingState(*st, false, on_importing_changed);
  if (!conn) { st->phase = ImportModalPhase::Failed; st->scan_error = "ConnectorsService is unavailable"; return; }

  std::weak_ptr<McpImportModalState> weak_st = st;
  std::weak_ptr<AppController> weak_ctrl = ctrl;
  conn->scanImportsAsync([weak_st, weak_ctrl, gen, stale](Result<proto::McpImportAllScan> res) {
    auto s = weak_st.lock();
    auto c = weak_ctrl.lock();
    if (!s || !c || s->req_gen != gen) return;
    if (!res) {
      s->phase = ImportModalPhase::Failed;
      s->scan_error = res.error().message;
      s->stale = stale;
    } else {
      s->scan = std::move(res.value());
      s->phase = ImportModalPhase::Preview;
      s->stale = stale;
      s->importing = false;
      s->risk_open = false;
      s->import_failure.clear();
      s->picked_ids = computeDefaultPicks(s->scan);
    }
    c->requestRecompose();
  });
}

void startImportAsync(const std::shared_ptr<McpImportModalState>& st, const std::shared_ptr<AppController>& ctrl,
                      const std::shared_ptr<ConnectorsController>& conn, std::vector<plugin::McpImportPick> picks,
                      std::function<void()> on_close, std::function<void(bool)> on_importing_changed) {
  if (!conn || st->phase != ImportModalPhase::Preview || st->importing || picks.empty()) return;
  st->stale = false;
  st->import_failure.clear();
  st->risk_open = false;
  syncImportingState(*st, true, on_importing_changed);
  const uint64_t gen = st->req_gen;
  ctrl->requestRecompose();

  std::weak_ptr<McpImportModalState> weak_st = st;
  std::weak_ptr<AppController> weak_ctrl = ctrl;
  std::weak_ptr<ConnectorsController> weak_conn = conn;
  conn->importServersAsync(
      std::move(picks),
      [weak_st, weak_ctrl, weak_conn, gen, close_cb = std::move(on_close),
       importing_cb = std::move(on_importing_changed)](Result<std::vector<plugin::McpImportItemOutcome>> res) {
        auto s = weak_st.lock();
        auto c = weak_ctrl.lock();
        if (!s || !c || s->req_gen != gen) return;
        if (!res) {
          syncImportingState(*s, false, importing_cb);
          s->import_failure = res.error().message;
          c->requestRecompose();
          return;
        }
        auto outcomes = std::move(res.value());
        const bool all_skipped = !outcomes.empty() && std::all_of(outcomes.begin(), outcomes.end(), [](const auto& o) {
          return o.status == plugin::McpImportItemOutcomeStatus::Skipped;
        });
        const bool all_imported = !outcomes.empty() && std::all_of(outcomes.begin(), outcomes.end(), [](const auto& o) {
          return o.status == plugin::McpImportItemOutcomeStatus::Imported;
        });

        // 三态结算：① 全 Skipped 自动重扫置顶告警；② 全 Imported 静默关闭；③ 混合/含失败切 Done 聚焦完成
        if (all_skipped) { startScanAsync(s, c, weak_conn.lock(), true, importing_cb); c->requestRecompose(); return; }
        syncImportingState(*s, false, importing_cb);
        if (all_imported) { if (close_cb) close_cb(); c->requestRecompose(); return; }
        s->results = std::move(outcomes);
        s->phase = ImportModalPhase::Done;
        s->need_focus_done = true;
        c->requestRecompose();
      });
}

void renderModalText(std::wstring_view text, float size, float line_h, int weight,
                     el::TokenId color_tok, el::Modifier mod = {}, bool single_line = false) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size; f.lineHeight = line_h; f.weight = weight;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f; tp.wrap = !single_line;
  if (single_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void drawModalButtonVisual(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ModalButtonVisual*>(vp);
  el::Color fill = v.rest_bg.mix(v.hover_bg, std::clamp(v.hoverT, 0.f, 1.f));
  if (v.activeT > 0.01f && v.active_bg.a() > 0) fill = fill.mix(v.active_bg, std::clamp(v.activeT, 0.f, 1.f));
  if (fill.a() > 0) cv.fillRoundRect(v.bounds, v.radius, fill);
  if (v.border_w > 0.f && v.border_col.a() > 0) cv.strokeRoundRect(v.bounds, v.radius, v.border_col, v.border_w);
}

el::NodeRef renderModalButton(const DshPalette& pal, ModalBtnVariant variant, std::wstring_view label,
                              bool disabled, std::function<void()> on_click, el::Slot leading = {}) {
  auto vis = std::make_shared<ModalButtonVisual>();
  const bool is_primary = (variant == ModalBtnVariant::Primary);
  const bool is_ghost_sm = (variant == ModalBtnVariant::GhostSm);
  vis->rest_bg = is_primary ? pal.btn_primary_fill : el::Color(0u);
  vis->hover_bg = disabled ? vis->rest_bg : (is_primary ? pal.btn_primary_hover : pal.bg_hover);
  vis->active_bg = is_primary ? pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f) : pal.bg_active;
  vis->border_col = (variant == ModalBtnVariant::Outline) ? pal.border_card : el::Color(0u);
  vis->border_w = (variant == ModalBtnVariant::Outline) ? 0.5f : 0.f;
  vis->radius = is_ghost_sm ? 8.f : 12.f;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Button; spec.layout = el::LayoutKind::Row;
  spec.visual = std::move(vis); spec.draw = &drawModalButtonVisual;
  spec.interactionPaint = disabled ? el::InteractionPaintPolicy::None : el::InteractionPaintPolicy::Animated;
  spec.hitTestable = true; spec.focusable = !disabled;
  spec.onEvent = disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click));

  return el::Emit(
      spec,
      el::Mod().fixedHeight(is_ghost_sm ? 28.f : 36.f).padding(is_ghost_sm ? 10.f : 14.f, 0.f).gapSize(6.f)
          .radius(is_ghost_sm ? 8.f : 12.f).opacity(disabled ? 0.4f : 1.f).alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center).cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      [&]() {
        if (leading) leading();
        renderModalText(label, is_ghost_sm ? 12.f : 14.f, is_ghost_sm ? 18.f : 20.f,
                        is_primary ? 500 : 400, is_primary ? primaryButtonFgToken() : el::Tk::kColorTextPrimary, {}, true);
      });
}

// 渲染 16×16 复选框 + 换行服务器名
void renderServerCheckbox(const DshPalette& pal, std::wstring_view name_w, bool checked, bool disabled,
                          std::function<void(bool)> on_change) {
  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Checkbox;
  spec.layout = el::LayoutKind::Row;
  spec.hitTestable = true;
  spec.focusable = !disabled;
  spec.onEvent = disabled ? el::EventFn{}
                          : el::ui::makeActivatableHandler([checked, cb = std::move(on_change)]() { if (cb) cb(!checked); });

  el::Emit(
      spec,
      el::Mod().growWeight(1.f).gapSize(8.f).radius(4.f).alignItems(el::Align::Start)
          .opacity(disabled ? 0.5f : 1.f).cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
      [&]() {
        el::ui::PaintBoxProps pb;
        pb.paint = [pal, checked, disabled](el::Canvas& cv, const el::Rect& r) {
          if (checked) {
            cv.fillRoundRect(r, 4.f, pal.btn_primary_fill);
            cv.drawLine({r.x + 3.6f, r.y + 8.2f}, {r.x + 6.6f, r.y + 11.2f}, pal.btn_primary_fg, 1.7f);
            cv.drawLine({r.x + 6.6f, r.y + 11.2f}, {r.x + 12.4f, r.y + 4.9f}, pal.btn_primary_fg, 1.7f);
          } else if (disabled) {
            // 禁用行整体叠有 0.5 透明度，提高未勾选框边框对比度并配柔和底色，保持清晰可见且区别于可勾选态
            cv.fillRoundRect(r, 4.f, pal.bg_subtle);
            cv.strokeRoundRect(r, 4.f, pal.text_secondary.withAlpha(0.70f), 1.f);
          } else {
            cv.fillRoundRect(r, 4.f, pal.bg_surface);
            cv.strokeRoundRect(r, 4.f, pal.border_l4, 0.5f);
          }
        };
        el::ui::PaintBox(pb, el::Mod().fixedWidth(16.f).fixedHeight(16.f).margin(el::Edges{0.f, 2.f, 0.f, 0.f}));
        renderModalText(name_w, 14.f, 20.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), true);
      });
}

// 渲染状态胶囊标签（点击固定 / 悬停弹出暗色无箭头 Popover 展示完整说明）
void renderRowTagBadge(const DshPalette& pal, const RowTag& tag, bool panel_hidden, uint64_t dismiss_epoch) {
  DshRichTooltipOpts tip_opts;
  tip_opts.placement = el::Placement::AboveCenter; tip_opts.delay_ms = 200;
  tip_opts.max_width = 280.f; tip_opts.open_on_click = true; tip_opts.disabled = panel_hidden;
  tip_opts.dismiss_epoch = dismiss_epoch;

  renderDshRichTooltip(tag.hint, tip_opts, [&]() {
    el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
    f.size = 11.f; f.lineHeight = 17.f; f.weight = 500;
    el::EmitSpec btn;
    btn.kind = el::ComponentKind::Button; btn.layout = el::LayoutKind::Stack;
    // 外层 renderDshRichTooltip(open_on_click=true) 已提供可聚焦容器，内层不再重复注册 Tab 停靠点
    btn.hitTestable = true; btn.focusable = false;

    el::Emit(btn, el::Mod().radius(999.f).cursorShape(el::CursorShape::Hand), [&]() {
      el::ui::PaintBoxProps pb;
      pb.measure = [text = tag.text, f](const el::Constraints&) -> el::Size {
        return {std::ceil(el::measureText(text, f, el::kInfinity, false).w) + 16.f, 19.f};
      };
      pb.paint = [text = tag.text, f, bg = pal.bg_module_platform, fg = pal.text_secondary](el::Canvas& cv, const el::Rect& r) {
        cv.fillRoundRect(r, r.h * 0.5f, bg);
        el::paintText(cv, text, f, {r.x + 8.f, r.y, std::max(0.f, r.w - 16.f), r.h}, fg, el::Align::Center, false, true);
      };
      el::ui::PaintBox(pb);
    });
  });
}

void renderPreviewServerRows(const std::vector<const proto::McpImportPreviewItem*>& items, bool panel_hidden,
                             bool modal_open, uint64_t dismiss_epoch,
                             const std::shared_ptr<McpImportModalState>& st,
                             const std::shared_ptr<AppController>& ctrl,
                             const PreviewView& view, const DshPalette& pal) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    for (const auto* item_ptr : items) {
      const auto& item = *item_ptr;
      const bool checked = st->picked_ids.contains(item.id);
      const bool clash = item.importable() && view.clashes.contains(normalizedServerKey(item.name));
      const auto tags = buildRowTags(item, clash);
      const std::wstring name_w = utf::utf8ToWide(item.name);

      el::ui::Key(fnv1a64("row:" + item.id), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Start), [&]() {
          renderServerCheckbox(pal, name_w, checked, st->importing || !item.importable(),
                               [st, ctrl, modal_open, item_copy = item](bool next) {
                                 if (!modal_open) return;
                                 togglePickItem(*st, item_copy, next);
                                 ctrl->requestRecompose();
                               });
          if (!tags.empty()) {
            el::ui::Row(el::Mod().gapSize(6.f).padding(0.f, 0.5f, 0.f, 0.f).alignItems(el::Align::Center), [&]() {
              for (const auto& tag : tags) {
                el::ui::Key(fnv1a64("tag:" + item.id + ":" + tag.key),
                            [&]() { renderRowTagBadge(pal, tag, panel_hidden, dismiss_epoch); });
              }
            });
          }
        });
      });
    }
  });
}

// 单来源滚动列表面板：隐藏面板置 opacity(0) + inert + hitTestable=false，保持占位撑高以防切换 Tab 时弹窗跳动
void renderSourcePanel(const proto::McpImportSourceScan& source, bool hidden, bool modal_open,
                       const std::shared_ptr<McpImportModalState>& st,
                       const std::shared_ptr<AppController>& ctrl,
                       const PreviewView& view, const DshPalette& pal, float panel_max_h) {
  const std::string panel_key = std::string("import_panel:") + std::string(proto::mcpImportSourceName(source.source));

  el::ui::Key(fnv1a64(panel_key), [&]() {
    auto scroll_dismiss_epoch = el::ui::UseState<uint64_t>(0u);
    auto last_scroll_offset = el::ui::UseState<float>(0.f);
    const uint64_t dismiss_epoch = scroll_dismiss_epoch.get();

    el::EmitSpec pspec;
    pspec.kind = el::ComponentKind::Box; pspec.layout = el::LayoutKind::Scroll;
    pspec.scroll.axis = el::Orientation::Vertical; pspec.scroll.showBar = !hidden;
    if (!hidden) {
      // 列表滚动时自动收起已点击固定的 Badge Tooltip，避免浮层脱离裁切区悬在标题栏或底栏上
      pspec.scroll.onOffsetObserved = [scroll_dismiss_epoch, last_scroll_offset](float offset) mutable {
        if (!scroll_dismiss_epoch.valid() || !last_scroll_offset.valid()) return;
        if (std::fabs(offset - last_scroll_offset.peek()) > 0.5f) {
          last_scroll_offset.mutate() = offset;
          scroll_dismiss_epoch.set(scroll_dismiss_epoch.peek() + 1u);
        }
      };
    }
    pspec.inert = hidden; pspec.hitTestable = !hidden;

    el::Emit(
        pspec,
        el::Mod().fillMaxWidth().maxSize(9999.f, panel_max_h).padding(4.f, 4.f, 8.f, 4.f).opacity(hidden ? 0.f : 1.f),
        [&]() {
          if (source.state != proto::McpImportFileState::Read || source.items.empty()) {
            renderModalText(formatFileStateMessage(source), 13.f, 18.f, 400,
                            el::Tk::kColorTextPlaceholder, el::Mod().fillMaxWidth());
            return;
          }
          const auto groups = groupSourceItems(source);
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(16.f), [&]() {
            for (const auto& grp : groups) {
              const std::string grp_key = grp.project_scope.empty() ? "grp:user" : ("grp:proj:" + grp.project_scope);
              el::ui::Key(fnv1a64(grp_key), [&]() {
                if (grp.project_scope.empty()) {
                  renderPreviewServerRows(grp.items, hidden, modal_open, dismiss_epoch, st, ctrl, view, pal);
                } else {
                  const std::wstring folder_w = utf::utf8ToWide(folderOfPath(grp.project_scope));
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    renderModalText(trFormat(L"项目 {project}", L"Project {project}", {{L"project", folder_w}}),
                                    13.f, 18.f, 500, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
                    renderPreviewServerRows(grp.items, hidden, modal_open, dismiss_epoch, st, ctrl, view, pal);
                  });
                }
              });
            }
          });
        });
  });
}

void renderDoneResults(const McpImportModalState& st, const DshPalette& pal) {
  std::unordered_map<std::string_view, const plugin::McpImportItemOutcome*> by_id;
  by_id.reserve(st.results.size());
  for (const auto& r : st.results) by_id.emplace(r.id, &r);

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    forEachScannedItem(st.scan, [&](const proto::McpImportPreviewItem& item) {
      auto it = by_id.find(item.id);
      if (it == by_id.end()) return;
      const OutcomeVisual ov = formatOutcome(*it->second, pal);
      const std::wstring name_w = utf::utf8ToWide(item.name);

      el::ui::Key(fnv1a64("res:" + item.id), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Start), [&]() {
          el::ui::Box(el::Mod().fixedHeight(20.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      [&]() { renderStateDot(ov.dot, ov.color); });
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
            renderModalText(name_w, 14.f, 20.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
            renderModalText(ov.text, 13.f, 18.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
          });
        });
      });
    });
  });
}

RiskConfirmModalProps buildRiskConfirmProps(const std::shared_ptr<AppController>& ctrl,
                                            const std::shared_ptr<ConnectorsController>& conn,
                                            const std::shared_ptr<McpImportModalState>& st,
                                            const PreviewView& view, bool open,
                                            const std::function<void()>& on_close,
                                            const std::function<void(bool)>& on_importing_changed) {
  RiskConfirmModalProps props;
  props.open = open && st->phase == ImportModalPhase::Preview && st->risk_open && !view.stdio_commands.empty();
  props.busy = st->importing;
  if (!props.open) return props;

  const bool single_cmd = (view.stdio_commands.size() == 1);
  std::wstring joined_cmds;
  const std::wstring sep = trFormat(L"”、“", L"”, “");
  for (size_t i = 0; i < view.stdio_commands.size(); ++i) {
    if (i > 0) joined_cmds.append(sep);
    joined_cmds += utf::utf8ToWide(view.stdio_commands[i]);
  }
  props.title = std::wstring(single_cmd ? ctrl->tr(L"运行本地命令？", L"Run a local command?")
                                        : ctrl->tr(L"运行本地命令？", L"Run local commands?"));
  props.body = trFormat(
      L"导入后，DSH 会以你的用户权限在本机运行“{commands}”，不经过沙箱。只导入你信任的命令。",
      L"After import, DSH runs “{commands}” on this computer with your user permissions, outside the sandbox. Import only commands you trust.",
      {{L"commands", joined_cmds}});
  props.acknowledge_label = std::wstring(
      single_cmd ? ctrl->tr(L"我了解这个命令会以我的权限运行", L"I understand this command runs with my permissions")
                 : ctrl->tr(L"我了解这些命令会以我的权限运行", L"I understand these commands run with my permissions"));
  props.cancel_label = std::wstring(ctrl->tr(L"取消", L"Cancel"));
  props.confirm_label = std::wstring(ctrl->tr(L"导入", L"Import"));
  props.on_cancel = [st, ctrl]() {
    st->risk_open = false;
    syncRiskOpenToController(ctrl, st, false);
    ctrl->requestRecompose();
  };
  props.on_confirm = [st, ctrl, conn, payload = collectImportPicks(view), close_cb = on_close,
                      importing_cb = on_importing_changed]() mutable {
    st->risk_open = false;
    syncRiskOpenToController(ctrl, st, false);
    startImportAsync(st, ctrl, conn, std::move(payload), std::move(close_cb), std::move(importing_cb));
  };
  return props;
}

}  // namespace

void renderMcpImportModal(const std::shared_ptr<AppController>& ctrl,
                          const std::shared_ptr<ConnectorsController>& conn,
                          const DshPalette& pal,
                          bool open,
                          std::function<void()> on_close,
                          std::function<void(bool)> on_importing_changed) {
  if (!ctrl) return;

  el::ui::Key(0x4D4350494D50ULL, [&]() {
    auto st = el::ui::UseMemo<std::shared_ptr<McpImportModalState>>(
        1u, []() { return std::make_shared<McpImportModalState>(); });
    auto was_open = el::ui::UseState<bool>(false);
    auto done_btn_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});

    // 打开上升沿重置并触发单次全源扫描；关闭下降沿保留快照参与退场动效，仅丢弃在途回调并收起嵌套态
    if (open && !was_open.peek()) {
      was_open.mutate() = true;
      st->resetSession();
      startScanAsync(st, ctrl, conn, /*stale=*/false, on_importing_changed);
    } else if (!open && was_open.peek()) {
      was_open.mutate() = false;
      ++st->req_gen;
      st->risk_open = false;
      st->need_focus_done = false;
      syncRiskOpenToController(ctrl, st, false);
      syncImportingState(*st, false, on_importing_changed, /*defer_notify=*/true);
    }

    const PreviewView view = (st->phase == ImportModalPhase::Preview) ? buildPreviewView(*st) : PreviewView{};
    const proto::McpImportSource shown = resolveShownSource(*st);
    const bool importing = st->importing;
    const bool has_importable = !view.importable.empty();
    const float win_w = el::currentWindow() ? el::currentWindow()->size().w : 1440.f;
    const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
    const float dialog_w = std::min(540.f, std::max(360.f, win_w - 48.f));
    const float max_body_h = std::max(160.f, std::min(800.f, win_h * 0.85f) - 124.f);
    // 扣除说明文案、报错横幅与来源标签栏高度，避免短窗口下出现内外双层滚动条
    const float panel_max_h = std::max(140.f, std::min(388.f, max_body_h - 132.f));

    auto requestClose = [st, ctrl, on_close, open]() {
      if (!open || st->importing) return;
      st->risk_open = false;
      syncRiskOpenToController(ctrl, st, false);
      if (on_close) on_close();
    };

    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"导入 MCP 服务器", L"Import MCP servers");
    dp.width = dialog_w;
    dp.maxBodyHeight = max_body_h;
    dp.titleWeight = 500;
    dp.closeOnEsc = true;
    dp.beforeClose = [st]() { return !st->importing; };
    dp.showClose = !importing;
    dp.closeOnClickModal = !importing;
    dp.autoFocus = true;
    dp.onClose = requestClose;
    // 退场动效完全卸载后再清空扫描快照与选中集，并通过 req_gen 代次守卫防止快速重开后过期 onClosed 误清活跃会话
    dp.onClosed = [st, close_gen = st->req_gen]() {
      if (st->req_gen != close_gen) return;
      st->scan = {};
      st->resetSession();
    };

    el::ui::Dialog(
        dp,
        [&]() {
          switch (st->phase) {
            case ImportModalPhase::Scanning:
              el::ui::Key(fnv1a64("phase:scanning"), [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                  renderStateDot(SessionDotState::Ongoing, pal.text_tertiary);
                  renderModalText(ctrl->tr(L"正在读取配置文件…", L"Reading configuration files…"),
                                  13.f, 20.f, 400, el::Tk::kColorTextPlaceholder);
                });
              });
              break;

            case ImportModalPhase::Failed:
              el::ui::Key(fnv1a64("phase:failed"), [&]() {
                const std::wstring msg = utf::utf8ToWide(st->scan_error);
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  renderModalText(trFormat(L"未能列出可导入的服务器：{message}",
                                           L"Couldn’t list the servers to import: {message}",
                                           {{L"message", msg}}),
                                  13.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().growWeight(1.f));
                  (void)renderModalButton(pal, ModalBtnVariant::GhostSm, ctrl->tr(L"重试", L"Retry"), false,
                                          [st, ctrl, conn, on_importing_changed, open]() {
                                            if (!open) return;
                                            startScanAsync(st, ctrl, conn, st->stale, on_importing_changed);
                                            ctrl->requestRecompose();
                                          });
                });
              });
              break;

            case ImportModalPhase::Preview:
              el::ui::Key(fnv1a64("phase:preview"), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
                  if (has_importable) {
                    renderModalText(
                        ctrl->tr(L"只导入名称和 URL 或命令；请求头、环境变量和认证请在导入后设置",
                                 L"Only the name and the URL or command are imported. Set up headers, environment variables, and authentication afterward."),
                        14.f, 22.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 8.f));
                  }
                  if (st->stale) {
                    renderModalText(
                        ctrl->tr(L"配置文件或已有的服务器有变化，已重新读取，请确认后再导入",
                                 L"The configuration files or your servers changed, so the list was read again. Review it, then import."),
                        13.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
                  }
                  if (!st->import_failure.empty()) {
                    const std::wstring fail_w = utf::utf8ToWide(st->import_failure);
                    renderModalText(trFormat(L"导入未完成：{message}", L"The import didn’t go through: {message}",
                                             {{L"message", fail_w}}),
                                    13.f, 18.f, 400, el::Tk::kColorDanger, el::Mod().fillMaxWidth());
                  }

                  static const std::vector<SegmentedSliderItem> tab_items = {
                      {"codex", L"Codex", false},
                      {"claude-code", L"Claude Code", false},
                      {"kimi-code", L"Kimi Code", false},
                      {"zcode", L"ZCode", false},
                      {"antigravity", L"Antigravity", false},
                  };
                  const std::string_view active_key = proto::mcpImportSourceName(shown);
                  // 使 5 来源分段滑块贴齐弹窗内容区全宽，消除右侧视觉留白
                  const float slider_w = std::max(280.f, dialog_w - 48.f);
                  el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
                    renderDshSegmentedSlider(
                        SegmentedSliderPreset::Control, tab_items, active_key, pal,
                        [st, ctrl, open](const std::string& next_key) {
                          if (!open || st->importing) return;
                          if (next_key == "claude-code") st->active_tab = proto::McpImportSource::ClaudeCode;
                          else if (next_key == "kimi-code") st->active_tab = proto::McpImportSource::KimiCode;
                          else if (next_key == "zcode") st->active_tab = proto::McpImportSource::ZCode;
                          else if (next_key == "antigravity") st->active_tab = proto::McpImportSource::Antigravity;
                          else st->active_tab = proto::McpImportSource::Codex;
                          ctrl->requestRecompose();
                        },
                        slider_w, importing);
                  });

                  // 同格叠放 5 个来源面板，切换来源时锁定最大高度杜绝弹窗跳动
                  el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
                    renderSourcePanel(st->scan.codex, shown != proto::McpImportSource::Codex, open, st, ctrl, view, pal, panel_max_h);
                    renderSourcePanel(st->scan.claude_code, shown != proto::McpImportSource::ClaudeCode, open, st, ctrl, view, pal, panel_max_h);
                    renderSourcePanel(st->scan.kimi_code, shown != proto::McpImportSource::KimiCode, open, st, ctrl, view, pal, panel_max_h);
                    renderSourcePanel(st->scan.zcode, shown != proto::McpImportSource::ZCode, open, st, ctrl, view, pal, panel_max_h);
                    renderSourcePanel(st->scan.antigravity, shown != proto::McpImportSource::Antigravity, open, st, ctrl, view, pal, panel_max_h);
                  });
                });
              });
              break;

            case ImportModalPhase::Done:
              el::ui::Key(fnv1a64("phase:done"), [&]() { renderDoneResults(*st, pal); });
              break;
          }
        },
        open,
        [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            if (st->phase == ImportModalPhase::Preview && has_importable) {
              const std::wstring picked_lbl =
                  trFormat(L"已选 {count} 个", L"{count} selected",
                           {{L"count", std::to_wstring(view.picks.size())}});
              renderModalText(picked_lbl, 13.f, 20.f, 400, el::Tk::kColorTextSecondary, {}, true);
            }
            el::ui::Box(el::Mod().growWeight(1.f));
            if (st->phase == ImportModalPhase::Scanning) {
              (void)renderModalButton(pal, ModalBtnVariant::Outline, ctrl->tr(L"取消", L"Cancel"), false, requestClose);
            } else if (st->phase == ImportModalPhase::Failed || (st->phase == ImportModalPhase::Preview && !has_importable)) {
              (void)renderModalButton(pal, ModalBtnVariant::Outline, ctrl->tr(L"关闭", L"Close"), false, requestClose);
            } else if (st->phase == ImportModalPhase::Preview) {
              (void)renderModalButton(pal, ModalBtnVariant::Outline, ctrl->tr(L"取消", L"Cancel"), importing, requestClose);
              const std::wstring btn_lbl =
                  importing ? std::wstring(ctrl->tr(L"正在导入…", L"Importing…"))
                            : std::wstring(ctrl->tr(L"导入", L"Import"));
              el::Slot spinner_slot;
              if (importing) {
                spinner_slot = [col = pal.btn_primary_fg]() { renderStateDot(SessionDotState::Ongoing, col, 14.f); };
              }
              (void)renderModalButton(
                  pal, ModalBtnVariant::Primary, btn_lbl, importing || view.picks.empty(),
                  [st, ctrl, conn, payload = collectImportPicks(view), has_stdio = !view.stdio_commands.empty(),
                   close_cb = on_close, importing_cb = on_importing_changed, open]() mutable {
                    if (!open) return;
                    if (has_stdio) {
                      st->risk_open = true;
                      syncRiskOpenToController(ctrl, st, true);
                      ctrl->requestRecompose();
                      return;
                    }
                    startImportAsync(st, ctrl, conn, std::move(payload), std::move(close_cb), std::move(importing_cb));
                  },
                  std::move(spinner_slot));
            } else {
              done_btn_ref.mutate() = renderModalButton(
                  pal, ModalBtnVariant::Primary, ctrl->tr(L"完成", L"Done"), false, requestClose);
            }
          });
        });

    // 切入 Done 结算阶段时自动聚焦「完成」按钮
    if (open && st->phase == ImportModalPhase::Done && st->need_focus_done) {
      st->need_focus_done = false;
      el::postDelayed(0.0, [done_btn_ref]() {
        if (done_btn_ref.valid() && done_btn_ref.peek().valid()) el::requestFocus(done_btn_ref.peek(), false);
      });
    }

    // 嵌套本地命令风险确认弹窗：严格排在导入弹窗之后发射，保证叠在上方且 Esc / Ctrl+W 优先仅关闭风险窗
    const RiskConfirmModalProps risk_props =
        buildRiskConfirmProps(ctrl, conn, st, view, open, on_close, on_importing_changed);
    if (risk_props.open != ctrl->isMcpImportRiskOpen()) {
      syncRiskOpenToController(ctrl, st, risk_props.open);
    }
    renderRiskConfirmModal(risk_props, pal);
  });
}

}  // namespace dsh::ui
