#include "ui/views/chat/chat_views.h"
#include "ui/views/chat/chat_process_view_internal.h"

#include "base/time_utils.h"
#include "ui/model/process_grouper.h"
#include "ui/model/secret_text_masker.h"
#include "ui/model/tool_card_projector.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/chat_context_view.h"
#include "ui/views/chat/chat_selection_index.h"
#include "ui/views/chat/chat_user_image.h"
#include "ui/views/chat/hero_whale_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string>

namespace dsh::ui {

void renderStreamingTailRow(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const std::vector<size_t>& visible_indices) {
  const float body_fs = ctrl->resolvedBodyFontSize();
  const float delta = body_fs - 14.f;
  const float secondary_fs = resolveSecondaryFontSize(body_fs);
  const auto policy = ChatPresentationPolicy::forMode(ctrl->config().step_display_mode);

  // 持久锚定 turn/start 时间戳（滚动卸载重挂不归零），仅当尚未收到 turn/start 时以首次挂载时刻兜底
  auto fallback_start_ms = el::ui::UseState<int64_t>(0);
  auto stream_reason_hover = el::ui::UseState(false);
  auto link_ctx_url = el::ui::UseState(std::wstring{});
  auto link_ctx_pos = el::ui::UseState<el::Point>({0.f, 0.f});
  auto link_ctx_open = el::ui::UseState(false);

  const bool running_now = ctrl->isAgentRunning();
  const bool holding_only = !running_now && ctrl->isTailHolding();

  if (fallback_start_ms.peek() == 0) fallback_start_ms.mutate() = nowEpochMs();
  const int64_t anchor_ms = ctrl->activeTurnStartMs() > 0 ? ctrl->activeTurnStartMs() : fallback_start_ms.peek();

  const auto& all_items = ctrl->activeItems();
  // 检查当前列表末尾是否已存在运行中 ProcessGroup（避免在 compact/standard 模式下与流式思考行重复展示）
  const bool has_live_group = hasLiveProcessGroupInActiveTurn(*ctrl);

  // 流式预处理缓存：仅在原文长度或首尾指纹变化时重算，避免滚动/悬停/光标帧重复剥离与拷贝
  struct LiveTextPrepCache {
    size_t raw_sr_size = 0;
    uint64_t raw_sr_fp = 0;
    std::wstring clean_sr;
    size_t raw_txt_size = 0;
    uint64_t raw_txt_fp = 0;
    std::wstring clean_txt;
  };
  auto prep_cache = el::ui::UseMemo<std::shared_ptr<LiveTextPrepCache>>(
      0x57B0u, []() { return std::make_shared<LiveTextPrepCache>(); });
  auto fingerprintW = [](const std::wstring& s) noexcept -> uint64_t {
    uint64_t h = 14695981039346656037ull ^ s.size();
    const size_t n = s.size();
    const size_t head = std::min<size_t>(n, 32);
    for (size_t i = 0; i < head; ++i) h = (h ^ static_cast<uint64_t>(s[i])) * 1099511628211ull;
    const size_t tail_start = (n > 64) ? (n - 64) : head;
    for (size_t i = tail_start; i < n; ++i) h = (h ^ static_cast<uint64_t>(s[i])) * 1099511628211ull;
    return h;
  };

  // 先剥离 <signature> 再判断是否有可见思考文本，防止签名流阶段闪现空「思考」行
  const auto& raw_sr = ctrl->streamingReasoning();
  if (!running_now || raw_sr.empty()) {
    prep_cache->raw_sr_size = 0;
    prep_cache->raw_sr_fp = 0;
    prep_cache->clean_sr.clear();
  } else {
    const uint64_t fp = fingerprintW(raw_sr);
    if (prep_cache->raw_sr_size != raw_sr.size() || prep_cache->raw_sr_fp != fp) {
      prep_cache->clean_sr = stripReasoningSignature(raw_sr);
      prep_cache->raw_sr_size = raw_sr.size();
      prep_cache->raw_sr_fp = fp;
    }
  }
  const std::wstring& clean_sr = prep_cache->clean_sr;
  const bool has_stream_reasoning = running_now && !clean_sr.empty();

  const auto& raw_txt = ctrl->streamingText();
  if (!running_now || raw_txt.empty()) {
    prep_cache->raw_txt_size = 0;
    prep_cache->raw_txt_fp = 0;
    prep_cache->clean_txt.clear();
  } else {
    const uint64_t fp = fingerprintW(raw_txt);
    if (prep_cache->raw_txt_size != raw_txt.size() || prep_cache->raw_txt_fp != fp) {
      prep_cache->clean_txt = stripActionCardFencesForDisplay(raw_txt, true);
      prep_cache->raw_txt_size = raw_txt.size();
      prep_cache->raw_txt_fp = fp;
    }
  }
  const std::wstring& clean_stream = prep_cache->clean_txt;
  const bool has_stream_text = hasNonWhitespace(clean_stream);

  const bool show_stream_reasoning =
      has_stream_reasoning && !(policy.step_grouping == StepGroupingMode::Collapsed && has_live_group);

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    // 1. 流式思考区（独立 Key 隔离条件子树的 Hook 槽位，展开态由 AppController 托管以跨落盘无缝继承）
    if (show_stream_reasoning) {
      el::ui::Key(0x57A1u, [&]() {
      const std::wstring preview_line = extractLatestReasoningPreview(clean_sr);
      const bool r_open = ctrl->isLiveReasoningOpen();
      const bool r_hot = stream_reason_hover.get();
      const el::Color r_fg = r_hot ? pal.text_secondary : pal.text_tertiary;
      const bool reasoning_active = !has_stream_text;

      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(24.f + delta)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            makeHoverClickHandler(stream_reason_hover, true, [ctrl]() {
              ctrl->setLiveReasoningOpen(!ctrl->isLiveReasoningOpen());
            }),
            [&]() {
              renderCrossFadeIconChevron(r_hot || r_open, r_open, DshIcon::ThinkBulb, 14.f + delta, r_fg, r_fg, false);
              if (policy.step_grouping == StepGroupingMode::Collapsed) {
                el::ui::Key(0x57A8u, [&]() {
                  // 首步纯思考在流式正文开始后立即切为闭合态文案「已思考」，与落盘后的 ProcessGroup 零跳变衔接
                  std::wstring grp_lbl =
                      reasoning_active
                          ? ProcessActivityCounts::formatLiveVerb(
                                ProcessActivityCategory::Thinking, ctrl->isEnglish(),
                                [&ctrl](const wchar_t* zh, const wchar_t* en) {
                                  return std::wstring(ctrl->tr(zh, en));
                                })
                          : std::wstring(ctrl->tr(L"已思考", L"Thought"));
                  if (reasoning_active && policy.live_process_detail && !preview_line.empty()) {
                    grp_lbl += L" · " + preview_line;
                  }
                  el::ui::TextShimmerProps sh;
                  sh.text = grp_lbl;
                  sh.active = reasoning_active;
                  sh.fontSize = body_fs;
                  sh.weight = 400;
                  sh.baseColor = r_fg;
                  sh.highlightColor = subtleShimmerHighlight(r_fg, ctrl->isDarkTheme());
                  el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
                });
              } else {
                el::ui::Key(0x57A9u, [&]() {
                  const std::wstring unified =
                      (!r_open && !preview_line.empty())
                          ? (std::wstring(ctrl->tr(L"思考", L"Think")) + L" · " + preview_line)
                          : std::wstring(ctrl->tr(L"思考", L"Think"));
                  el::ui::Stack(
                      el::Mod()
                          .growWeight(1.f)
                          .fixedHeight(24.f + delta)
                          .alignItems(el::Align::Start)
                          .justifyContent(el::Justify::Center)
                          .clipContent(),
                      [&]() {
                        el::ui::TextShimmerProps psh;
                        psh.text = unified;
                        psh.active = reasoning_active;
                        psh.fontSize = secondary_fs;
                        psh.weight = 400;
                        psh.baseColor = r_fg;
                        psh.highlightColor = subtleShimmerHighlight(r_fg, ctrl->isDarkTheme());
                        psh.ellipsis = false;
                        el::ui::TextShimmer(psh, el::Mod().fillMaxWidth());
                        if (!r_open && !preview_line.empty()) renderRightEdgeFade(pal.bg_canvas);
                      });
                });
              }
            });

        renderAnimatedDisclosure(r_open, [&]() {
          renderLiveReasoningBody(ctrl, clean_sr, pal, body_fs, secondary_fs);
        });
      });
      });
    }

    // 2. 流式助手正文（复用 buildChatMarkdownProps，确保流式→落盘零样式跳变，支持图片与链接右键菜单）
    if (has_stream_text) {
      el::ui::Key(0x57A2u, [&]() {
        const int active_t = ctrl->activeTurnNav().empty() ? 1 : ctrl->activeTurnNav().back().turn;
        el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, show_stream_reasoning ? 12.f : 0.f, 0.f, 0.f), [&]() {
          auto mp = buildChatMarkdownProps(
              ctrl, clean_stream, body_fs, active_t, true, {},
              [link_ctx_url, link_ctx_pos, link_ctx_open](std::wstring_view url, el::Point p) mutable {
                link_ctx_url.set(std::wstring(url));
                link_ctx_pos.set(p);
                link_ctx_open.set(true);
              },
              makeChatMarkdownSelectionHandler(ctrl, ChatMarkdownSelectionSite{
                  .key = L"streaming:assistant",
                  .kind = QuoteSourceKind::AssistantProse,
                  .turn_key = std::to_wstring(active_t),
                  .message_id = L"streaming:assistant",
                  .streaming = true,
                  .settled = false,
                  .raw_markdown = clean_stream,
              }));
          el::ui::Markdown(mp, el::Mod().fillMaxWidth());
        });
      });
    }
    if (link_ctx_open.get()) {
      el::ui::Key(0x57A3u, [&]() {
        const std::wstring cur_url = link_ctx_url.get();
        const el::Point pos = link_ctx_pos.get();
        el::OverlaySpec os;
        os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZMessage));
        os.hasAnchorRect = true;
        os.anchorRect = {pos.x, pos.y, 1.f, 1.f};
        os.placement = el::Placement::BelowStart;
        os.dismissOnOutsideClick = true;
        os.onDismiss = [link_ctx_open]() mutable { link_ctx_open.set(false); };
        el::EmitSpec mspec;
        mspec.kind = el::ComponentKind::Box;
        mspec.layout = el::LayoutKind::Column;
        mspec.hitTestable = true;
        el::EmitOverlay(
            os, mspec,
            el::Mod().minSize(188.f, 0.f).background(pal.bg_elevated)
                .border(pal.border_card, 0.5f).radius(12.f).padding(4.f).gapSize(2.f),
            [&]() {
              auto emitAct = [&](std::wstring_view lbl, DshIcon ic, std::function<void()> fn) {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(28.f).padding(8.f, 0.f).gapSize(8.f)
                        .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([link_ctx_open, f = std::move(fn)]() mutable {
                      link_ctx_open.set(false);
                      if (f) f();
                    }),
                    [&]() {
                      renderDshIcon(ic, 13.f, pal.text_secondary);
                      el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                      lf.size = 12.5f;
                      el::ui::TextProps tp{lbl, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &lf;
                      el::ui::Text(tp);
                    });
              };
              emitAct(ctrl->tr(L"在侧栏打开", L"Open in sidebar"), DshIcon::PanelRight,
                      [ctrl, cur_url]() { ctrl->openChatLink(cur_url); });
              emitAct(ctrl->tr(L"在浮窗打开", L"Open in floating pane"), DshIcon::Maximize,
                      [ctrl, cur_url]() { ctrl->openChatLinkInFloat(cur_url); });
              emitAct(ctrl->tr(L"在默认应用中打开", L"Open in default app"), DshIcon::ExternalLink,
                      [ctrl, cur_url]() { ctrl->openExternalPath(cur_url); });
              emitAct(ctrl->tr(L"复制链接 / 路径", L"Copy link / path"), DshIcon::Copy,
                      [ctrl, cur_url]() {
                        ctrl->copyTextWithToast(cur_url, std::wstring(ctrl->tr(L"已复制链接", L"Copied link")));
                      });
            });
      });
    }

    // 3. 底部 RunningStatus（TurnTail 下方自动抑制，holding 态隐形占位防闪塌）
    const bool tail_follows_turn_tail =
        !show_stream_reasoning && !has_stream_text && !visible_indices.empty() &&
        visible_indices.back() < all_items.size() &&
        all_items[visible_indices.back()].kind == ChatDisplayItem::Kind::TurnTail;
    if (tail_follows_turn_tail) return;

    const bool preceded_by_steering =
        !show_stream_reasoning && !has_stream_text && !visible_indices.empty() &&
        visible_indices.back() < all_items.size() &&
        all_items[visible_indices.back()].kind == ChatDisplayItem::Kind::Steering;

    bool preceded_by_output = show_stream_reasoning || has_stream_text;
    if (!preceded_by_output && !visible_indices.empty() && visible_indices.back() < all_items.size()) {
      const auto k = all_items[visible_indices.back()].kind;
      preceded_by_output = (k != ChatDisplayItem::Kind::User &&
                            k != ChatDisplayItem::Kind::Steering &&
                            k != ChatDisplayItem::Kind::TurnTrigger);
    }

    const el::Color deep_blue = ctrl->isDarkTheme() ? el::Color(0xFF7D9ADFu) : el::Color(0xFF345DBAu);
    const el::Color deep_hi = ctrl->isDarkTheme() ? el::Color(0xFF8ABCFDu) : el::Color(0xFF243D80u);
    const el::Color soft_divider = ctrl->isDarkTheme() ? el::Color(0x13FFFFFFu) : el::Color(0x0E000000u);
    const float running_top_gap = (show_stream_reasoning || has_stream_text) ? 8.f : 0.f;

    el::TransitionSpec div_ts;
    div_ts.mask = el::kTransOpacity;
    div_ts.durationMs = 160;
    div_ts.curve = el::Easing::EaseInOut;
    const float div_target = (preceded_by_output && !holding_only) ? 1.f : 0.f;

    auto drawRunningRow = [&]() {
      el::ui::Stack(
          el::Mod()
              .fillMaxWidth()
              .padding(0.f, running_top_gap, 0.f, 0.f)
              .alignItems(el::Align::Start)
              .opacity(holding_only ? 0.f : 1.f),
          [&]() {
            el::ui::Key(0x57B1u, [&]() {
              el::EmitSpec div_spec;
              div_spec.kind = el::ComponentKind::Box;
              div_spec.layout = el::LayoutKind::Stack;
              div_spec.hitTestable = false;
              div_spec.transition = div_ts;
              el::Emit(div_spec, el::Mod()
                                     .fillMaxWidth()
                                     .fixedHeight(0.5f)
                                     .background(soft_divider)
                                     .opacity(div_target));
            });
            el::ui::Key(0x57B2u, [&]() {
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .padding(0.f, 8.f, 0.f, 0.f)
                      .fixedHeight(36.f + delta)
                      .gapSize(6.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderAnimatedRunningWhale(14.f + delta, deep_blue);
                    renderLiveDurationShimmer(anchor_ms, ctrl->isEnglish(), !holding_only,
                                              std::max(8.f, body_fs - 2.f), deep_blue, deep_hi);
                  });
            });
          });
    };

    if (preceded_by_steering) {
      el::ui::Key(0x57B3u, [&]() {
        renderPresenceFadeSlide(true, -12.f, el::Mod().fillMaxWidth(), drawRunningRow, 140, 100);
      });
    } else {
      el::ui::Key(0x57B4u, drawRunningRow);
    }

    // 4. 运行中 Steering 气泡即时回显（紧贴 RunningStatus 下方 0px、无半透明闪变、支持纯附件与操作行）
    if (running_now) {
      el::ui::Key(0x57B5u, [&]() {
        const auto& qps = ctrl->queuedPrompts();
        const float col_w = resolveChatContentWidth(ctrl);
        const float max_bubble_w = std::min(col_w * 0.702f, resolveCenterPaneWidth(ctrl) * 0.82f);
        auto fmtBytes = [](int64_t bytes) -> std::wstring {
          if (bytes <= 0) return {};
          wchar_t buf[32]{};
          if (bytes < 1024) std::swprintf(buf, 32, L"%lld B", static_cast<long long>(bytes));
          else if (bytes < 1024 * 1024) std::swprintf(buf, 32, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
          else std::swprintf(buf, 32, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
          return buf;
        };

        size_t steer_idx = 0;
        for (const auto& q : qps) {
          if (!q.steering) continue;
          const bool has_atts = !q.attachment_metas.empty();
          if (q.text.empty() && !has_atts) continue;
          const float top_gap = (steer_idx++ == 0) ? 0.f : 4.f;
          el::ui::Key(fnv1a64(q.id), [&]() {
            auto row_hover = el::ui::UseState(false);
            auto copied_until = el::ui::UseState<int64_t>(0);
            const bool hot = row_hover.get();
            const bool copied = (copied_until.get() > nowEpochMs());
            std::vector<std::wstring> image_paths;
            for (const auto& att : q.attachment_metas) {
              if (att.is_image && !att.local_path.empty()) image_paths.push_back(att.local_path);
            }
            auto preview_urls = el::ui::UseState(std::vector<std::wstring>{});
            if (preview_urls.peek() != image_paths) preview_urls.mutate() = image_paths;
            el::ui::Column(
                el::Mod().fillMaxWidth().padding(0.f, top_gap, 0.f, 0.f).gapSize(6.f).alignItems(el::Align::End),
                [row_hover](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerEnter) row_hover.set(true);
                  else if (ev.type == el::EventType::PointerLeave) row_hover.set(false);
                  return false;
                },
                [&]() {
                  el::ui::Column(el::Mod().gapSize(8.f).alignItems(el::Align::End), [&]() {
                    if (has_atts) {
                      el::ui::Row(
                          el::Mod().maxSize(max_bubble_w, el::kInfinity).gapSize(8.f).wrapItems(true)
                              .justifyContent(el::Justify::End).alignItems(el::Align::Center),
                          [&]() {
                            const bool multi_att = (q.attachment_metas.size() > 1);
                            size_t img_idx = 0;
                            for (size_t i = 0; i < q.attachment_metas.size(); ++i) {
                              const auto& att = q.attachment_metas[i];
                              el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                                if (att.is_image && !att.local_path.empty()) {
                                  renderUserMessageImage(
                                      ctrl, pal, {att.local_path, att.name, att.width, att.height},
                                      {multi_att, &preview_urls.peek(), img_idx++});
                                } else {
                                  const std::wstring fname =
                                      att.name.empty() ? std::wstring(ctrl->tr(L"文件", L"File")) : att.name;
                                  std::wstring ext = std::filesystem::path(fname).extension().wstring();
                                  if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
                                  for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towupper(ch));
                                  const std::wstring btxt = fmtBytes(att.bytes);
                                  std::wstring meta = ext;
                                  if (!btxt.empty()) meta += (meta.empty() ? L"" : L" · ") + btxt;
                                  el::ui::Row(
                                      el::Mod().fixedWidth(240.f).fixedHeight(64.f).background(pal.bg_card_fill)
                                          .border(pal.border_card, 0.5f).radius(16.f).padding(12.f, 8.f).gapSize(10.f)
                                          .alignItems(el::Align::Center),
                                      [&]() {
                                        renderFileTypeBadge(fname, 28.f);
                                        el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                                          el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                                          nf.size = 14.f;
                                          nf.weight = 500;
                                          el::ui::TextProps np{fname, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                          np.fontSpec = &nf;
                                          np.maxLines = 1;
                                          np.ellipsis = true;
                                          el::ui::Text(np, el::Mod().fillMaxWidth());
                                          if (!meta.empty()) {
                                            el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                                            mf.size = 12.f;
                                            el::ui::TextProps mp{meta, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                            mp.fontSpec = &mf;
                                            el::ui::Text(mp);
                                          }
                                        });
                                      });
                                }
                              });
                            }
                          });
                    }

                    if (!q.text.empty()) {
                      const std::wstring display_txt = maskUserSecretsForDisplay(q.text);
                      el::ui::Box(
                          el::Mod()
                              .maxSize(max_bubble_w, el::kInfinity)
                              .background(pal.bg_user_bubble)
                              .radius(20.f)
                              .padding(16.f, 10.f),
                          [&]() {
                            el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                            uf.size = body_fs;
                            uf.lineHeight = body_fs + 10.f;
                            el::ui::TextProps ut{display_txt, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                            ut.fontSpec = &uf;
                            ut.selectable = true;
                            el::ui::Text(ut);
                          });
                    }
                  });

                  // 保持与正式用户气泡一致的 24px 底部操作槽（悬停显现复制，认领落地时零高度跳动）
                  el::ui::Row(
                      el::Mod().fixedHeight(24.f).gapSize(4.f).alignItems(el::Align::Center)
                          .opacity(hot || copied ? 1.f : 0.f),
                      [&]() {
                        if (!q.text.empty()) {
                          renderDshTooltip(
                              copied ? ctrl->tr(L"已复制", L"Copied") : ctrl->tr(L"复制", L"Copy"),
                              el::Placement::BelowCenter,
                              [&]() {
                                renderSmallIconBtn(
                                    24.f,
                                    [&]() {
                                      if (copied) renderVecIcon(L"check", 12.f, pal.success);
                                      else renderDshIcon(DshIcon::Copy, 14.f, pal.text_tertiary);
                                    },
                                    [ctrl, txt = q.text, copied_until]() mutable {
                                      ctrl->copyToClipboard(txt);
                                      copied_until.set(nowEpochMs() + 1500);
                                      el::postDelayed(1.55, [copied_until]() mutable {
                                        if (copied_until.valid()) copied_until.set(0);
                                      });
                                    });
                              },
                              {}, 350);
                        }
                      });
                });
          });
        }
      });
    }
  });
}

}  // namespace dsh::ui
