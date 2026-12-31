#include "ui/views/chat/chat_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/native_file_drag.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

std::wstring formatIntWithCommasCard(int64_t v) {
  std::wstring s = std::to_wstring(v < 0 ? -v : v);
  for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), 1, L',');
  return v < 0 ? (L"-" + s) : s;
}

// >=100 取整、省略尾部 .0
std::wstring formatTokensCompactCard(int64_t tok) {
  if (tok < 1000) return std::to_wstring(tok);
  auto fmtScaled = [](int64_t val, int64_t unit, const wchar_t* suf) -> std::wstring {
    const double scaled = static_cast<double>(val) / static_cast<double>(unit);
    if (scaled >= 99.95) return std::to_wstring(static_cast<int64_t>(std::llround(scaled))) + suf;
    const int64_t tenths = static_cast<int64_t>(std::llround(scaled * 10.0));
    if (tenths % 10 == 0) return std::to_wstring(tenths / 10) + suf;
    return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10) + suf;
  };
  if (tok < 1'000'000) return fmtScaled(tok, 1000, L"K");
  return fmtScaled(tok, 1'000'000, L"M");
}

// 缓存命中率格式化：省略多余 .0（85% / 100%），非完全命中永不四舍五入至 100%
std::wstring formatCacheHitOneDecimal(int64_t cache_read, int64_t uncached_input, int64_t cache_write) {
  const int64_t denom = cache_read + uncached_input + cache_write;
  if (denom <= 0 || cache_read <= 0) return L"0%";
  if (uncached_input == 0 && cache_write == 0) return L"100%";
  double pct = (static_cast<double>(cache_read) * 100.0) / static_cast<double>(denom);
  if (pct >= 99.95) pct = 99.9;
  const int64_t tenths = static_cast<int64_t>(std::llround(pct * 10.0));
  if (tenths % 10 == 0) return std::to_wstring(tenths / 10) + L"%";
  return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10) + L"%";
}

void emitCardText(std::wstring_view text, float size, el::TokenId color_tok, int weight = 400,
                  bool mono = false, bool one_line = false, el::Modifier mod = {},
                  float line_height = 0.f) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  if (line_height > 0.f) f.lineHeight = line_height;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void renderHoverDiffPopoverBody(const std::shared_ptr<AppController>& ctrl, const ChangedFileEntry& f) {
  const std::wstring lw = utf::utf8ToWide(f.diff_before_utf8);
  const std::wstring rw = utf::utf8ToWide(f.diff_after_utf8);
  el::ui::CodeDiffProps dp;
  dp.leftText = lw;
  dp.rightText = rw;
  const std::wstring left_title = std::wstring(ctrl->tr(L"原文件", L"Before"));
  dp.leftTitle = left_title.c_str();
  dp.rightTitle = f.rel_path.c_str();
  dp.language = f.language.empty() ? L"text" : f.language.c_str();
  dp.fontSize = static_cast<float>(ctrl->codeFontSizePx());
  dp.sideBySide = false;
  dp.collapseUnchanged = true;
  dp.contextLines = 2;
  dp.framed = false;
  el::ui::CodeDiffView(dp, el::Mod().fillMaxWidth().fixedHeight(196.f));
}

std::wstring fileBasenameW(const std::wstring& path) {
  std::filesystem::path p(path);
  const std::wstring fn = p.filename().wstring();
  return fn.empty() ? path : fn;
}

void renderSingleDeliverableTile(const std::shared_ptr<AppController>& ctrl,
                                 const DeliverableFileItem& d,
                                 const DshPalette& pal) {
  auto tile_hover = el::ui::UseState(false);
  auto drag_armed = el::ui::UseState(false);
  auto drag_fired = el::ui::UseState(false);
  auto press_pt = el::ui::UseState(el::Point{});
  const bool is_remote = ctrl->isActiveWorkspaceRemote();

  auto resolveFullPath = [ctrl, fp = d.path]() -> std::wstring {
    std::filesystem::path target(fp);
    if (target.is_relative() && !ctrl->activeWorkspacePath().empty() && !ctrl->isActiveWorkspaceRemote()) {
      target = std::filesystem::path(ctrl->activeWorkspacePath()) / target;
    }
    return target.wstring();
  };

  std::vector<el::ui::ContextMenuItem> ctx_items;
  ctx_items.push_back({L"preview", std::wstring(ctrl->tr(L"在侧边栏预览", L"Preview in sidebar"))});
  ctx_items.push_back({L"add_chat", std::wstring(ctrl->tr(L"添加到对话", L"Add to chat"))});
  if (!is_remote) {
    ctx_items.push_back({L"open_sys", std::wstring(ctrl->tr(L"使用系统默认应用打开", L"Open with default app"))});
    ctx_items.push_back({L"reveal", std::wstring(ctrl->tr(L"在文件管理器中显示", L"Reveal in File Explorer"))});
  }
  ctx_items.push_back({L"copy_path", std::wstring(ctrl->tr(L"复制文件路径", L"Copy path")), {}, {}, false, true, false});

  auto runAction = [ctrl, fp = d.path, resolveFullPath](const std::wstring& cmd) {
    if (cmd == L"preview") {
      ctrl->openWorkspaceFileInDock(fp);
    } else if (cmd == L"add_chat") {
      const bool has_sp = (fp.find(L' ') != std::wstring::npos);
      ctrl->appendComposerDraft(has_sp ? (L"@\"" + fp + L"\" ") : (L"@" + fp + L" "));
    } else if (cmd == L"open_sys") {
      ctrl->openExternalPath(resolveFullPath());
    } else if (cmd == L"reveal") {
      ctrl->revealPathInFileManager(fp);
    } else if (cmd == L"copy_path") {
      ctrl->copyTextWithToast(resolveFullPath(), std::wstring(ctrl->tr(L"已复制文件路径", L"Path copied")));
    }
  };

  el::ui::ContextMenuProps cm;
  cm.items = &ctx_items;
  cm.minWidth = 200.f;
  cm.onCommand = runAction;

  // ContextMenu 自身是 Stack 容器，必须由外层承接 growWeight 才能在 1/2 列网格中均分宽度
  el::ui::ContextMenu(cm, [&]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(60.f)
            .padding(10.f, 8.f)
            .gapSize(10.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        pal.bg_card_fill, pal.bg_card_fill_hover, 16.f, pal.border_hairline, 0.5f,
        [ctrl, fp = d.path, resolveFullPath, is_remote, tile_hover, drag_armed, drag_fired, press_pt](el::Event& ev) mutable {
          if (ev.type == el::EventType::PointerEnter) { tile_hover.set(true); return false; }
          if (ev.type == el::EventType::PointerLeave) {
            tile_hover.set(false);
            drag_armed.set(false);
            return false;
          }
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            press_pt.set(ev.pos);
            drag_armed.set(true);
            drag_fired.set(false);
            return true;
          }
          if (ev.type == el::EventType::PointerMove && drag_armed.peek() && !drag_fired.peek() && !is_remote) {
            const el::Point p0 = press_pt.peek();
            if (exceedsSystemDragThreshold(ev.pos.x - p0.x, ev.pos.y - p0.y)) {
              drag_fired.set(true);
              drag_armed.set(false);
              tile_hover.set(false);
              (void)startNativeFileDrag(resolveFullPath());
              return true;
            }
          }
          if (ev.type == el::EventType::PointerUp && ev.button == 0) {
            const bool should_open = drag_armed.peek() && !drag_fired.peek();
            drag_armed.set(false);
            drag_fired.set(false);
            if (should_open) ctrl->openWorkspaceFileInDock(fp);
            return true;
          }
          return false;
        },
        [&]() {
          el::ui::Box(
              el::Mod()
                  .fixedWidth(40.f)
                  .fixedHeight(40.f)
                  .background(pal.bg_card_tile)
                  .border(pal.border_hairline, 0.5f)
                  .radius(10.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center),
              [&]() { renderFileTypeBadge(d.path, 22.f); });

          el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
            emitCardText(d.filename, 13.f, el::Tk::kColorTextPrimary, 500, false, true, el::Mod().fillMaxWidth());
            const bool hov = tile_hover.get();
            std::wstring fallback_sub;
            if (d.description.empty()) {
              std::wstring ext = std::filesystem::path(d.path).extension().wstring();
              if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
              for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towupper(ch));
              fallback_sub = ext.empty() ? std::wstring(ctrl->tr(L"文件", L"File")) : ext;
            }
            const std::wstring sub = hov ? std::wstring(ctrl->tr(L"在侧边栏预览", L"Preview in sidebar"))
                                         : (d.description.empty() ? fallback_sub : d.description);
            emitCardText(sub, 10.5f, el::Tk::kColorTextPlaceholder, 400, false, true, el::Mod().fillMaxWidth());
          });

          {
            std::vector<el::ui::DropdownItem> dd_items;
            dd_items.push_back({L"add_chat", std::wstring(ctrl->tr(L"添加到对话", L"Add to chat"))});
            if (!is_remote) {
              dd_items.push_back({L"open_sys", std::wstring(ctrl->tr(L"使用系统默认应用打开", L"Open with default app"))});
              dd_items.push_back({L"reveal", std::wstring(ctrl->tr(L"在文件管理器中显示", L"Reveal in File Explorer"))});
            }
            dd_items.push_back({L"copy_path", std::wstring(ctrl->tr(L"复制文件路径", L"Copy path")), {}, false, true, false});
            el::ui::DropdownProps dp;
            dp.items = &dd_items;
            dp.placement = el::Placement::BelowEnd;
            dp.minWidth = 192.f;
            dp.onCommand = runAction;
            el::ui::Dropdown(dp, [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedWidth(26.f).fixedHeight(26.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  [](el::Event& ev) {
                    // 拦截冒泡，避免点击「...」按钮时同时触发外层卡片打开预览
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() { renderDshIcon(DshIcon::MoreHorizontal, 14.f, pal.text_tertiary); });
            });
          }
        });
  }, el::Mod().growWeight(1.f));
}

struct TurnUsageMetricItem {
  std::wstring label;
  std::wstring value;
  std::wstring suffix;
};

struct TurnUsageDisplayModel {
  std::wstring title;
  std::wstring total_text;
  std::wstring model_label;
  std::wstring joined_models;
  std::vector<TurnUsageMetricItem> rows;
};

el::FontSpec makeTurnUsageFont(int weight, bool tabular) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = 12.f;
  f.weight = weight;
  f.lineHeight = 18.f;
  f.tabularNums = tabular;
  return f;
}

void emitTurnUsageText(std::wstring_view text,
                       el::TokenId color_tok,
                       int weight,
                       bool tabular,
                       bool one_line = false,
                       el::Align align = el::Align::Start,
                       el::Modifier mod = {}) {
  el::FontSpec f = makeTurnUsageFont(weight, tabular);
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  tp.wrap = false;
  tp.align = align;
  if (one_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

// 统一构造本轮用量明细展示数据，供宽度测量与面板渲染共用
TurnUsageDisplayModel buildTurnUsageDisplayModel(const std::shared_ptr<AppController>& ctrl,
                                                 const TurnUsageBreakdown& ub) {
  const int64_t total_tok = ub.uncached_input + ub.cache_read + ub.cache_write + ub.output;
  TurnUsageDisplayModel dm;
  dm.title = std::wstring(ctrl->tr(L"本轮用量", L"Turn usage"));
  dm.total_text = formatIntWithCommasCard(total_tok) + L" tok";
  dm.model_label = std::wstring(ctrl->tr(L"提供方 / 模型", L"Provider / Model"));

  for (size_t ri = 0; ri < ub.routes.size(); ++ri) {
    if (ri > 0) dm.joined_models += L", ";
    const auto& r = ub.routes[ri];
    dm.joined_models += r.provider.empty() ? r.model : (r.provider + L"/" + r.model);
  }

  if (ub.cache_read > 0) {
    dm.rows.push_back({std::wstring(ctrl->tr(L"缓存命中", L"Cache hit")),
                       formatCacheHitOneDecimal(ub.cache_read, ub.uncached_input, ub.cache_write),
                       {}});
  }
  dm.rows.push_back({std::wstring(ctrl->tr(L"未缓存输入", L"Uncached input")),
                     formatIntWithCommasCard(ub.uncached_input) + L" tok",
                     {}});
  if (ub.cache_read > 0) {
    dm.rows.push_back({std::wstring(ctrl->tr(L"缓存读取", L"Cached input")),
                       formatIntWithCommasCard(ub.cache_read) + L" tok",
                       {}});
  }
  if (ub.cache_write > 0) {
    dm.rows.push_back({std::wstring(ctrl->tr(L"缓存写入", L"Cache write")),
                       formatIntWithCommasCard(ub.cache_write) + L" tok",
                       {}});
  }
  const std::wstring r_suf =
      ub.reasoning > 0
          ? [&]() {
              std::wstring s = std::wstring(ctrl->tr(L"（其中推理 {tokens} tok）",
                                                     L" ({tokens} tok reasoning)"));
              return replaceWideToken(std::move(s), L"{tokens}", formatIntWithCommasCard(ub.reasoning));
            }()
          : std::wstring{};
  dm.rows.push_back({std::wstring(ctrl->tr(L"输出", L"Output")),
                     formatIntWithCommasCard(ub.output) + L" tok",
                     r_suf});
  return dm;
}

}  // namespace

// 按 stat-dialog 宽度约束（min 300px / max 440px，视口留 12px 边距）根据实际内容计算气泡卡片宽度
float measureTurnUsagePopoverWidth(const std::shared_ptr<AppController>& ctrl,
                                   const TurnUsageBreakdown& ub) {
  const TurnUsageDisplayModel dm = buildTurnUsageDisplayModel(ctrl, ub);
  const el::FontSpec title_font = makeTurnUsageFont(500, false);
  const el::FontSpec total_font = makeTurnUsageFont(500, true);
  const el::FontSpec label_font = makeTurnUsageFont(400, false);
  const el::FontSpec value_font = makeTurnUsageFont(400, true);

  auto measureW = [](const std::wstring& s, const el::FontSpec& f) -> float {
    return s.empty() ? 0.f : el::measureText(s, f, el::kInfinity, false).w;
  };

  float max_inner_w = 14.f + 6.f + measureW(dm.title, title_font) + 16.f + measureW(dm.total_text, total_font);
  if (!dm.joined_models.empty()) {
    const float lw = std::max(76.f, measureW(dm.model_label, label_font));
    max_inner_w = std::max(max_inner_w, lw + 16.f + measureW(dm.joined_models, label_font));
  }
  for (const auto& row : dm.rows) {
    const float lw = std::max(76.f, measureW(row.label, label_font));
    const float vw = measureW(row.value, value_font) + measureW(row.suffix, value_font);
    max_inner_w = std::max(max_inner_w, lw + 16.f + vw);
  }

  const float win_w = el::currentWindow() ? el::currentWindow()->size().w : 1440.f;
  const float vw_cap = std::max(200.f, win_w - 24.f);
  const float min_w = std::min(300.f, vw_cap);
  const float max_w = std::min(440.f, vw_cap);
  return std::clamp(std::ceil(max_inner_w) + 32.f + 2.f, min_w, max_w);
}

// TurnTail 用量明细浮层内容
void renderTurnUsagePopoverContent(const std::shared_ptr<AppController>& ctrl,
                                   const TurnUsageBreakdown& ub,
                                   const DshPalette& pal) {
  const TurnUsageDisplayModel dm = buildTurnUsageDisplayModel(ctrl, ub);
  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .gapSize(16.f)
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::SpaceBetween),
        [&]() {
          el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderDshIcon(DshIcon::DatabaseModels, 14.f, pal.text_primary);
            emitTurnUsageText(dm.title, el::Tk::kColorTextPrimary, 500, false);
          });
          emitTurnUsageText(dm.total_text, el::Tk::kColorTextPrimary, 500, true);
        });

    // 标题下方分割线：上 8px / 下 10px，1px 高度避免低 DPI 像素对齐消失
    el::ui::Box(el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(1.f)
                    .margin(el::Edges(0.f, 8.f, 0.f, 10.f))
                    .background(pal.border_hairline));

    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
      if (!dm.joined_models.empty()) {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Center), [&]() {
          emitTurnUsageText(dm.model_label, el::Tk::kColorTextPlaceholder, 400, false);
          emitTurnUsageText(dm.joined_models, el::Tk::kColorTextSecondary, 400, false, true,
                            el::Align::End, el::Mod().growWeight(1.f));
        });
      }

      for (const auto& row : dm.rows) {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .gapSize(16.f)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::SpaceBetween),
            [&]() {
              emitTurnUsageText(row.label, el::Tk::kColorTextPlaceholder, 400, false);
              if (row.suffix.empty()) {
                emitTurnUsageText(row.value, el::Tk::kColorTextSecondary, 400, true);
              } else {
                el::ui::Row(el::Mod().alignItems(el::Align::Center), [&]() {
                  emitTurnUsageText(row.value, el::Tk::kColorTextSecondary, 400, true);
                  emitTurnUsageText(row.suffix, el::Tk::kColorTextPlaceholder, 400, true);
                });
              }
            });
      }
    });
  });
}

void renderTurnChangedFilesCard(const std::shared_ptr<AppController>& ctrl,
                                int turn,
                                const std::vector<ChangedFileEntry>& files,
                                const DshPalette& pal) {
  if (files.empty()) return;

  // 单文件 60px 两行卡片：独立 Key 隔离 1↔N 切换时的 Hook 槽位，避免 Popover/UseState 槽位碰撞
  if (files.size() == 1) {
    el::ui::Key(0xCF01u, [&]() {
      const auto& f = files.front();
      auto row_hover = el::ui::UseState(false);
      el::ui::PopoverProps pop;
      pop.trigger = el::ui::PopoverTrigger::Hover;
      pop.placement = el::Placement::AboveStart;
      pop.width = 480.f;
      pop.showArrow = false;
      pop.showBorder = false;
      pop.paddingX = 0.f;
      pop.paddingY = 0.f;
      pop.anchorMargin = 8.f;
      pop.showAfter = 500;
      pop.disabled = f.diff_before_utf8.empty() && f.diff_after_utf8.empty();

      el::ui::Popover(
          pop,
          [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(60.f)
                    .padding(10.f, 8.f)
                    .gapSize(10.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                pal.bg_card_fill, pal.bg_card_fill_hover, 16.f, pal.border_hairline, 0.5f,
                [ctrl, turn, files, row_hover](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerEnter) { row_hover.set(true); return false; }
                  if (ev.type == el::EventType::PointerLeave) { row_hover.set(false); return false; }
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->openTurnDiffInDock(turn, files, 0);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  el::ui::Box(
                      el::Mod()
                          .fixedWidth(40.f)
                          .fixedHeight(40.f)
                          .background(pal.bg_card_tile)
                          .border(pal.border_hairline, 0.5f)
                          .radius(10.f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center),
                      [&]() { renderFileTypeBadge(f.rel_path, 22.f); });

                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                    const std::wstring title =
                        std::wstring(ctrl->tr(L"已编辑 ", L"Edited ")) + fileBasenameW(f.rel_path);
                    emitCardText(title, 13.f, el::Tk::kColorTextPrimary, 500, false, true, el::Mod().fillMaxWidth());
                    if (row_hover.get()) {
                      emitCardText(ctrl->tr(L"在侧边栏预览", L"Preview in sidebar"), 11.5f, el::Tk::kColorTextPlaceholder);
                    } else {
                      renderDiffStatBadges(f.added, f.removed, 11.5f, true);
                    }
                  });
                });
          },
          [ctrl, &f]() { renderHoverDiffPopoverBody(ctrl, f); });
    });
    return;
  }

  // 多文件 60px 头部 + 分层底色列表（前 4 项常显 + 左对齐「全部 N 个文件」/「收起」）
  el::ui::Key(0xCF02u, [&]() {
    auto show_all = el::ui::UseState(false);
    auto hdr_hover = el::ui::UseState(false);
    const size_t initial_cap = 4;

    int tot_add = 0;
    int tot_rem = 0;
    for (const auto& f : files) {
      tot_add += f.added;
      tot_rem += f.removed;
    }

    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 0.5f).radius(16.f).clipContent(),
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(60.f)
                  .padding(10.f, 8.f)
                  .gapSize(10.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              pal.bg_card_fill, pal.bg_card_fill_hover, 0.f, el::Color(0u), 0.f,
              [ctrl, turn, files, hdr_hover](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerEnter) { hdr_hover.set(true); return false; }
                if (ev.type == el::EventType::PointerLeave) { hdr_hover.set(false); return false; }
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  ctrl->openTurnDiffInDock(turn, files, 0);
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                el::ui::Box(
                    el::Mod()
                        .fixedWidth(40.f)
                        .fixedHeight(40.f)
                        .background(pal.bg_card_tile)
                        .border(pal.border_hairline, 0.5f)
                        .radius(10.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center),
                    [&]() { renderDshIcon(DshIcon::SplitColumns, 18.f, pal.text_secondary); });

                el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                  std::wstring hdr = std::wstring(ctrl->tr(L"已编辑 {count} 个文件",
                                                            L"Edited {count} files"));
                  hdr = replaceWideToken(std::move(hdr), L"{count}", std::to_wstring(files.size()));
                  emitCardText(hdr, 13.f, el::Tk::kColorTextPrimary, 500, false, true, el::Mod().fillMaxWidth());
                  if (hdr_hover.get()) {
                    emitCardText(ctrl->tr(L"在侧边栏预览", L"Preview in sidebar"), 11.5f, el::Tk::kColorTextPlaceholder);
                  } else {
                    renderDiffStatBadges(tot_add, tot_rem, 11.5f, true);
                  }
                });
              });

          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
          el::ui::Column(el::Mod().fillMaxWidth().padding(6.f, 6.f).gapSize(2.f), [&]() {
            const size_t visible_n = show_all.get() ? files.size() : std::min(files.size(), initial_cap);
            for (size_t i = 0; i < visible_n; ++i) {
              const auto& f = files[i];
              el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                el::ui::PopoverProps pop;
                pop.trigger = el::ui::PopoverTrigger::Hover;
                pop.placement = el::Placement::AboveStart;
                pop.width = 480.f;
                pop.showArrow = false;
                pop.showBorder = false;
                pop.paddingX = 0.f;
                pop.paddingY = 0.f;
                pop.anchorMargin = 8.f;
                pop.showAfter = 500;
                pop.disabled = f.diff_before_utf8.empty() && f.diff_after_utf8.empty();

                el::ui::Popover(
                    pop,
                    [&]() {
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fillMaxWidth().fixedHeight(28.f).padding(8.f, 0.f).gapSize(8.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                          [ctrl, turn, files, i](el::Event& ev) {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              ctrl->openTurnDiffInDock(turn, files, i);
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            emitCardText(f.rel_path, 12.f, el::Tk::kColorTextSecondary, 400, false, true, el::Mod().growWeight(1.f));
                            renderDiffStatBadges(f.added, f.removed, 11.f, true);
                          });
                    },
                    [ctrl, &f]() { renderHoverDiffPopoverBody(ctrl, f); });
              });
            }

            if (files.size() > initial_cap) {
              const std::wstring more_lbl =
                  show_all.get()
                      ? std::wstring(ctrl->tr(L"收起", L"Show less"))
                      : [&]() {
                          std::wstring s = std::wstring(ctrl->tr(L"全部 {count} 个文件",
                                                                 L"All {count} files"));
                          return replaceWideToken(std::move(s), L"{count}",
                                                   std::to_wstring(files.size()));
                        }();
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fillMaxWidth().fixedHeight(26.f).padding(8.f, 0.f).alignItems(el::Align::Center).gapSize(4.f).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  [show_all](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      show_all.set(!show_all.peek());
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    emitCardText(more_lbl, 11.5f, el::Tk::kColorTextSecondary);
                    renderSpringChevron(show_all.get(), 11.f, pal.text_tertiary, false);
                  });
            }
          });
        });
  });
}

void renderTurnDeliverablesGrid(const std::shared_ptr<AppController>& ctrl,
                                const std::vector<DeliverableFileItem>& files,
                                const DshPalette& pal) {
  if (files.empty()) return;
  auto show_all = el::ui::UseState(false);
  const bool two_col = (files.size() > 1 && resolveChatContentWidth(ctrl) >= 620.f);
  const size_t initial_cap = 4;
  const size_t head_count = std::min(files.size(), initial_cap);

  auto emitSlice = [&](size_t begin_idx, size_t end_idx) {
    if (!two_col) {
      for (size_t i = begin_idx; i < end_idx; ++i) {
        el::ui::Key(static_cast<uint64_t>(0xD5700u + i), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth(), [&]() { renderSingleDeliverableTile(ctrl, files[i], pal); });
        });
      }
      return;
    }
    for (size_t i = begin_idx; i < end_idx; i += 2) {
      el::ui::Key(static_cast<uint64_t>(0xD5800u + i), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::ui::Key(static_cast<uint64_t>(0xD5700u + i), [&]() { renderSingleDeliverableTile(ctrl, files[i], pal); });
          if (i + 1 < end_idx) {
            el::ui::Key(static_cast<uint64_t>(0xD5700u + i + 1), [&]() { renderSingleDeliverableTile(ctrl, files[i + 1], pal); });
          } else {
            el::ui::Box(el::Mod().growWeight(1.f));
          }
        });
      });
    }
  };

  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 2.f).gapSize(10.f), [&]() {
    emitSlice(0, head_count);
    if (files.size() > initial_cap) {
      renderAnimatedDisclosure(show_all.get(), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          emitSlice(initial_cap, files.size());
        });
      });

      const std::wstring toggle_lbl =
          show_all.get()
              ? std::wstring(ctrl->tr(L"收起", L"Show less"))
              : [&]() {
                  std::wstring s = std::wstring(ctrl->tr(L"全部 {count} 个文件",
                                                         L"All {count} files"));
                  return replaceWideToken(std::move(s), L"{count}", std::to_wstring(files.size()));
                }();
      el::ui::Row(
          el::Mod().fillMaxWidth().justifyContent(el::Justify::Center).alignItems(el::Align::Center),
          [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(26.f).padding(10.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                [show_all](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    show_all.set(!show_all.peek());
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  emitCardText(toggle_lbl, 12.f, el::Tk::kColorTextSecondary);
                  renderSpringChevron(show_all.get(), 11.f, pal.text_tertiary, false);
                });
          });
    }
  });
}

}  // namespace dsh::ui
