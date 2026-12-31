#include "ui/views/inspect/inspect_views.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 详情标签页拆分：概述/预览/参数/结果/Schema/系统提示词/工具/更新/选项/用量/计时/JSON
enum class InspectorTab : int {
  Overview = 0,
  Rendered = 1,
  Payload = 2,
  Result = 3,
  Schema = 4,
  SystemPrompt = 5,
  Tools = 6,
  UpdateDiff = 7,
  Options = 8,
  Usage = 9,
  Timing = 10,
  RawJson = 11,
};

struct DecodedInspectorCache {
  std::string session_id;
  uint64_t chat_gen = UINT64_MAX;
  uint64_t seq = UINT64_MAX;
  uint64_t result_seq = UINT64_MAX;
  bool has_output = false;
  std::string type;
  std::string call_id;
  int64_t duration_ms = -1;
  uint64_t hydrate_gen = 0;
  std::wstring rendered_w;
  std::wstring input_w;
  std::wstring output_w;
  std::wstring schema_w;
  std::wstring sys_w;
  std::wstring prev_sys_w;
  std::wstring tools_w;
  std::wstring prev_tools_w;
  std::wstring options_w;
  std::wstring raw_w;
};

DshIcon inspectorKindIcon(TrajectoryCellKind kind) noexcept {
  switch (kind) {
    case TrajectoryCellKind::System:    return DshIcon::SettingsGear;
    case TrajectoryCellKind::User:      return DshIcon::UserOutline;
    case TrajectoryCellKind::Context:   return DshIcon::InfoCircle;
    case TrajectoryCellKind::Compacted: return DshIcon::CompactCircle;
    case TrajectoryCellKind::Assistant: return DshIcon::Sparkle;
    case TrajectoryCellKind::Tool:
    case TrajectoryCellKind::SubTool:   return DshIcon::WrenchTool;
    case TrajectoryCellKind::Event:     return DshIcon::InfoCircle;
  }
  return DshIcon::InfoCircle;
}

std::wstring formatExactInt(int64_t v) {
  std::wstring s = std::to_wstring(v < 0 ? -v : v);
  for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), 1, L',');
  return v < 0 ? (L"-" + s) : s;
}

void renderKeyValueRow(std::wstring_view key, std::wstring_view val, const DshPalette& pal, bool mono = false) {
  if (val.empty()) return;
  el::ui::Row(
      el::Mod().fillMaxWidth().padding(0.f, 5.f).gapSize(12.f).alignItems(el::Align::Start),
      [&]() {
        el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
        kf.size = 12.f;
        kf.lineHeight = 18.f;
        el::ui::TextProps kp{key, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        kp.fontSpec = &kf;
        el::ui::Text(kp, el::Mod().fixedWidth(116.f));

        el::FontSpec vf = el::Tok::font(mono ? el::Tk::kFontMono : el::Tk::kFontBase);
        vf.size = 12.f;
        vf.lineHeight = 18.f;
        vf.tabularNums = mono;
        el::ui::TextProps vp{val, mono ? el::Tk::kFontMono : el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        vp.fontSpec = &vf;
        vp.selectable = true;
        el::ui::Text(vp, el::Mod().growWeight(1.f));
      });
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
}

bool looksLikeJsonW(std::wstring_view text) noexcept {
  for (wchar_t ch : text) {
    if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') continue;
    return ch == L'{' || ch == L'[';
  }
  return false;
}

}  // namespace

void renderTrajectoryInspectorPane(const std::shared_ptr<AppController>& ctrl,
                                   const TrajectoryRow& row,
                                   const DshPalette& pal,
                                   std::function<void()> on_close) {
  const auto& ins = row.inspector;
  auto active_tab_st = el::ui::UseState(static_cast<int>(InspectorTab::Overview));
  auto show_unix_ts = el::ui::UseState(false);
  auto hydrate_tick = el::ui::UseState<uint64_t>(0);
  (void)hydrate_tick.get();
  auto cache_holder = el::ui::UseState(std::make_shared<DecodedInspectorCache>());
  auto cache = cache_holder.peek();

  const std::string& cur_sid = ctrl->activeSessionId();
  const uint64_t cur_gen = ctrl->chatViewGeneration();
  if (cache->session_id != cur_sid || cache->chat_gen != cur_gen ||
      cache->seq != ins.seq || cache->result_seq != ins.result_seq ||
      cache->has_output != ins.has_output || cache->type != ins.event_type ||
      cache->call_id != ins.call_id || cache->duration_ms != ins.duration_ms) {
    cache->session_id = cur_sid;
    cache->chat_gen = cur_gen;
    cache->seq = ins.seq;
    cache->result_seq = ins.result_seq;
    cache->has_output = ins.has_output;
    cache->type = ins.event_type;
    cache->call_id = ins.call_id;
    cache->duration_ms = ins.duration_ms;
    cache->rendered_w.clear();
    cache->input_w.clear();
    cache->output_w.clear();
    cache->schema_w = utf::utf8ToWide(ins.schema_json);
    cache->sys_w = ins.system_prompt ? utf::utf8ToWide(*ins.system_prompt) : std::wstring{};
    cache->prev_sys_w = ins.prev_system_prompt ? utf::utf8ToWide(*ins.prev_system_prompt) : std::wstring{};
    cache->tools_w = ins.tools_json ? utf::utf8ToWide(*ins.tools_json) : std::wstring{};
    cache->prev_tools_w = ins.prev_tools_json ? utf::utf8ToWide(*ins.prev_tools_json) : std::wstring{};
    cache->options_w = ins.options_json ? utf::utf8ToWide(*ins.options_json) : std::wstring{};
    cache->raw_w.clear();

    // 优先从内存中的活跃展示项秒级预填工具入参/输出预览，随后异步替换为磁盘/快照完整载荷
    if (!ins.call_id.empty()) {
      bool matched = false;
      for (const auto& it : ctrl->activeItems()) {
        if (it.call_id == ins.call_id) {
          if (!it.tool_args_utf8.empty()) cache->input_w = utf::utf8ToWide(it.tool_args_utf8);
          if (!it.tool_output_utf8.empty()) cache->output_w = utf::utf8ToWide(it.tool_output_utf8);
          matched = true;
          break;
        }
        for (const auto& sc : it.sub_calls) {
          if (sc.call_id == ins.call_id) {
            if (!sc.args_utf8.empty()) cache->input_w = utf::utf8ToWide(sc.args_utf8);
            if (!sc.output_utf8.empty()) cache->output_w = utf::utf8ToWide(sc.output_utf8);
            matched = true;
            break;
          }
        }
        if (matched) break;
      }
    }

    if (ins.seq > 0) {
      const uint64_t req_gen = ++cache->hydrate_gen;
      ctrl->loadTrajectoryInspectorDetailAsync(
          ins.seq, ins.result_seq,
          [cache, req_gen, hydrate_tick](TrajectoryRowDetail d) mutable {
            if (!cache || cache->hydrate_gen != req_gen) return;
            if (!d.rendered_markdown.empty()) {
              cache->rendered_w = utf::utf8ToWide(d.rendered_markdown);
            }
            if (!d.input_text.empty()) {
              cache->input_w = utf::utf8ToWide(d.input_text);
            }
            if (!d.output_text.empty()) {
              cache->output_w = utf::utf8ToWide(d.output_text);
            }
            if (!d.raw_json.empty()) {
              cache->raw_w = utf::utf8ToWide(d.raw_json);
            }
            if (hydrate_tick.valid()) hydrate_tick.set(hydrate_tick.peek() + 1);
          });
    }
  }

  const bool has_sys_diff = !cache->sys_w.empty() && !cache->prev_sys_w.empty() && cache->sys_w != cache->prev_sys_w;
  const bool has_tools_diff = !cache->tools_w.empty() && !cache->prev_tools_w.empty() && cache->tools_w != cache->prev_tools_w;
  const bool has_any_diff = has_sys_diff || has_tools_diff;
  const bool has_usage =
      (ins.uncached_input_tokens + ins.cache_read_tokens + ins.cache_write_tokens +
       ins.output_tokens + ins.reasoning_tokens + ins.cumulative_context_tokens) > 0;
  const bool has_timing = (ins.timestamp_ms > 0 || ins.duration_ms > 0 || ins.ttft_ms >= 0 || ins.decode_ms >= 0);

  // 动态组装详情标签页
  std::vector<SlidingTabItem> tabs;
  tabs.push_back({static_cast<int>(InspectorTab::Overview), ctrl->tr(L"概述", L"Summary")});
  if (!cache->rendered_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::Rendered), ctrl->tr(L"预览", L"Preview")});
  }
  if (!cache->input_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::Payload),
                    !ins.call_id.empty() ? ctrl->tr(L"参数", L"Payload") : ctrl->tr(L"输入", L"Input")});
  }
  if (!cache->output_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::Result),
                    !ins.call_id.empty() ? ctrl->tr(L"结果", L"Result") : ctrl->tr(L"输出", L"Output")});
  }
  if (!cache->schema_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::Schema), L"Schema"});
  }
  if (!cache->sys_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::SystemPrompt), ctrl->tr(L"系统提示词", L"System Prompt")});
  }
  if (!cache->tools_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::Tools), ctrl->tr(L"工具", L"Tools")});
  }
  if (has_any_diff) {
    tabs.push_back({static_cast<int>(InspectorTab::UpdateDiff), ctrl->tr(L"更新", L"Update")});
  }
  if (!cache->options_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::Options), ctrl->tr(L"选项", L"Options")});
  }
  if (has_usage) {
    tabs.push_back({static_cast<int>(InspectorTab::Usage), ctrl->tr(L"用量", L"Usage")});
  }
  if (has_timing) {
    tabs.push_back({static_cast<int>(InspectorTab::Timing), ctrl->tr(L"计时", L"Timing")});
  }
  if (!cache->raw_w.empty()) {
    tabs.push_back({static_cast<int>(InspectorTab::RawJson), L"JSON"});
  }

  int cur_tab = active_tab_st.get();
  bool tab_valid = false;
  for (const auto& t : tabs) {
    if (t.key == cur_tab) { tab_valid = true; break; }
  }
  if (!tab_valid && !tabs.empty()) {
    cur_tab = tabs.front().key;
    active_tab_st.mutate() = cur_tab;
  }

  // 右侧贴边检查器面板（左侧 0.5px 竖向细线，无外圈重框）
  el::ui::Row(el::Mod().fillMaxSize().background(pal.bg_surface), [&]() {
    el::ui::Box(el::Mod().fixedWidth(0.5f).fillMaxHeight().background(pal.border_hairline));

    el::ui::Column(el::Mod().growWeight(1.f).fillMaxHeight().clipContent(), [&]() {
      // 顶部标题与操作栏
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(38.f)
              .padding(12.f, 0.f, 8.f, 0.f)
              .gapSize(8.f)
              .alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(inspectorKindIcon(row.cell_kind), 14.f,
                          row.is_error ? pal.danger : pal.text_secondary);

            const std::wstring hdr =
                !ins.tool_name.empty() ? utf::utf8ToWide(ins.tool_name)
                                       : (row.type + L" #" + std::to_wstring(row.seq));
            el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
            tf.size = 12.5f;
            tf.weight = 600;
            el::ui::TextProps tp{hdr, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
            tp.fontSpec = &tf;
            tp.maxLines = 1;
            tp.ellipsis = true;
            el::ui::Text(tp, el::Mod().growWeight(1.f));

            if (row.compacted) {
              el::ui::TagProps ct;
              ct.text = ctrl->tr(L"已压缩", L"Compacted");
              ct.size = el::ControlSize::Sm;
              ct.effect = el::ui::TagEffect::Plain;
              el::ui::Tag(ct);
            }

            renderDshTooltip(
                ctrl->tr(L"复制当前内容", L"Copy current content"),
                el::Placement::BelowEnd,
                [&]() {
                  renderSmallIconBtn(
                      26.f,
                      [&]() { renderDshIcon(DshIcon::Copy, 13.f, pal.text_secondary); },
                      [ctrl, cur_tab, cache, summary = row.summary]() {
                        std::wstring payload;
                        switch (static_cast<InspectorTab>(cur_tab)) {
                          case InspectorTab::Rendered: payload = cache->rendered_w; break;
                          case InspectorTab::Payload: payload = cache->input_w; break;
                          case InspectorTab::Result: payload = cache->output_w; break;
                          case InspectorTab::Schema: payload = cache->schema_w; break;
                          case InspectorTab::SystemPrompt: payload = cache->sys_w; break;
                          case InspectorTab::Tools: payload = cache->tools_w; break;
                          case InspectorTab::Options: payload = cache->options_w; break;
                          case InspectorTab::RawJson: payload = cache->raw_w; break;
                          default: payload = cache->raw_w.empty() ? summary : cache->raw_w; break;
                        }
                        if (!payload.empty()) {
                          ctrl->copyTextWithToast(payload, std::wstring(ctrl->tr(L"已复制到剪贴板", L"Copied to clipboard")));
                        }
                      },
                      false, 6.f);
                },
                {}, 350);

            // 关闭检查器按钮（松开按键生效）
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fixedWidth(26.f)
                    .fixedHeight(26.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                el::ui::makeClickHandler(std::move(on_close)),
                [&]() { renderVecIcon(L"close", 13.f, pal.text_secondary); });
          });

      // 横向标签栏 + 0.5px 底线
      el::ui::ScrollProps th_sp;
      th_sp.axis = el::Orientation::Horizontal;
      th_sp.showBar = false;
      el::ui::Scroll(th_sp, el::Mod().fillMaxWidth().fixedHeight(30.f).padding(12.f, 0.f), [&]() {
        renderSlidingUnderlineTabs(
            tabs, cur_tab, pal.accent,
            30.f, 16.f, 12.f,
            [active_tab_st](int k) mutable { active_tab_st.set(k); });
      });
      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

      // 主体滚动区
      el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(14.f, 10.f).gapSize(10.f), [&]() {
          switch (static_cast<InspectorTab>(cur_tab)) {
            case InspectorTab::Overview: {
              renderKeyValueRow(ctrl->tr(L"事件类型", L"Event Type"), utf::utf8ToWide(ins.event_type), pal, true);
              renderKeyValueRow(ctrl->tr(L"序列号 (seq)", L"Sequence"), std::to_wstring(ins.seq), pal, true);
              renderKeyValueRow(ctrl->tr(L"轮次 / 步骤", L"Turn / Step"),
                                std::to_wstring(ins.turn) + L" / " + std::to_wstring(ins.step), pal, true);
              if (ins.request_num > 0) {
                renderKeyValueRow(ctrl->tr(L"请求序号", L"Request #"), L"#" + std::to_wstring(ins.request_num), pal, true);
              }
              if (!ins.provider.empty() || !ins.model.empty()) {
                renderKeyValueRow(ctrl->tr(L"模型路由", L"Provider / Model"),
                                  utf::utf8ToWide(ins.provider + (ins.provider.empty() ? "" : " · ") + ins.model), pal, true);
              }
              if (!ins.tool_name.empty()) {
                renderKeyValueRow(ctrl->tr(L"工具名称", L"Tool"), utf::utf8ToWide(ins.tool_name), pal, true);
              }
              if (!ins.call_id.empty()) {
                renderKeyValueRow(ctrl->tr(L"调用 ID", L"Call ID"), utf::utf8ToWide(ins.call_id), pal, true);
              }
              if (!ins.finish_reason.empty()) {
                renderKeyValueRow(ctrl->tr(L"结束原因", L"Finish Reason"), utf::utf8ToWide(ins.finish_reason), pal, true);
              }
              if (ins.duration_ms > 0) {
                renderKeyValueRow(ctrl->tr(L"耗时", L"Duration"), std::to_wstring(ins.duration_ms) + L" ms", pal, true);
              }
              if (!row.summary.empty()) {
                renderKeyValueRow(ctrl->tr(L"摘要", L"Summary"), row.summary, pal, false);
              }
              break;
            }

            case InspectorTab::Rendered: {
              el::ui::MarkdownProps mp;
              mp.markdown = cache->rendered_w;
              mp.fontSize = 13.f;
              mp.selectable = true;
              mp.enableGfm = true;
              mp.enableLatex = true;
              mp.enableMermaid = true;
              el::ui::Markdown(mp, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::Payload: {
              el::ui::CodeBlockProps in_cb;
              in_cb.code = cache->input_w;
              in_cb.language = looksLikeJsonW(cache->input_w) ? L"json" : L"text";
              in_cb.showHeader = true;
              in_cb.title = !ins.call_id.empty() ? (ctrl->isEnglish() ? L"Parameters" : L"参数 JSON")
                                                 : (ctrl->isEnglish() ? L"Input" : L"输入内容");
              in_cb.showLineNumbers = true;
              el::ui::CodeBlock(in_cb, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::Result: {
              el::ui::CodeBlockProps out_cb;
              out_cb.code = cache->output_w;
              out_cb.language = looksLikeJsonW(cache->output_w) ? L"json" : L"text";
              out_cb.showHeader = true;
              out_cb.title = !ins.call_id.empty() ? (ctrl->isEnglish() ? L"Result" : L"输出结果")
                                                  : (ctrl->isEnglish() ? L"Output" : L"输出内容");
              out_cb.showLineNumbers = true;
              el::ui::CodeBlock(out_cb, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::Schema: {
              const std::wstring schema_title = std::wstring(ctrl->tr(L"工具 Schema", L"Tool Schema"));
              el::ui::CodeBlockProps cb;
              cb.code = cache->schema_w;
              cb.language = L"json";
              cb.showHeader = true;
              cb.title = schema_title.c_str();
              cb.showLineNumbers = true;
              el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::SystemPrompt: {
              el::ui::CodeBlockProps cb;
              cb.code = cache->sys_w;
              cb.language = L"markdown";
              cb.showHeader = true;
              cb.title = ctrl->isEnglish() ? L"System Prompt" : L"系统提示词";
              cb.showLineNumbers = true;
              el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::Tools: {
              el::ui::CodeBlockProps cb;
              cb.code = cache->tools_w;
              cb.language = L"json";
              cb.showHeader = true;
              cb.title = ctrl->isEnglish() ? L"Tools Schema" : L"工具定义";
              cb.showLineNumbers = true;
              el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::UpdateDiff: {
              if (has_sys_diff) {
                el::ui::CodeDiffProps dp;
                dp.leftText = cache->prev_sys_w;
                dp.rightText = cache->sys_w;
                dp.leftTitle = ctrl->isEnglish() ? L"Prev System" : L"原系统提示词";
                dp.rightTitle = ctrl->isEnglish() ? L"Current System" : L"当前系统提示词";
                dp.language = L"markdown";
                dp.sideBySide = false;
                dp.collapseUnchanged = true;
                el::ui::CodeDiffView(dp, el::Mod().fillMaxWidth().fixedHeight(300.f));
              }
              if (has_tools_diff) {
                el::ui::CodeDiffProps dp;
                dp.leftText = cache->prev_tools_w;
                dp.rightText = cache->tools_w;
                dp.leftTitle = ctrl->isEnglish() ? L"Prev Tools" : L"原工具定义";
                dp.rightTitle = ctrl->isEnglish() ? L"Current Tools" : L"当前工具定义";
                dp.language = L"json";
                dp.sideBySide = false;
                dp.collapseUnchanged = true;
                el::ui::CodeDiffView(dp, el::Mod().fillMaxWidth().fixedHeight(300.f));
              }
              break;
            }

            case InspectorTab::Options: {
              el::ui::CodeBlockProps cb;
              cb.code = cache->options_w;
              cb.language = L"json";
              cb.showHeader = true;
              cb.title = ctrl->isEnglish() ? L"Request Options JSON" : L"请求选项 JSON";
              el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
              break;
            }

            case InspectorTab::Usage: {
              const int64_t total_in = ins.uncached_input_tokens + ins.cache_read_tokens + ins.cache_write_tokens;
              const int hit_pct = total_in > 0
                                      ? static_cast<int>(std::min<int64_t>(100, (ins.cache_read_tokens * 100 + total_in / 2) / total_in))
                                      : 0;
              const int64_t content_out = std::max<int64_t>(0, ins.output_tokens - ins.reasoning_tokens);
              renderKeyValueRow(ctrl->tr(L"本次请求输入", L"Total Input"), formatExactInt(total_in) + L" tok", pal, true);
              if (total_in > 0) {
                renderKeyValueRow(ctrl->tr(L"缓存命中率", L"Cache Hit"), std::to_wstring(hit_pct) + L"%", pal, true);
              }
              renderKeyValueRow(ctrl->tr(L"未缓存输入", L"Uncached Input"), formatExactInt(ins.uncached_input_tokens) + L" tok", pal, true);
              if (ins.cache_read_tokens > 0) {
                renderKeyValueRow(ctrl->tr(L"缓存读取", L"Cache Read"), formatExactInt(ins.cache_read_tokens) + L" tok", pal, true);
              }
              if (ins.cache_write_tokens > 0) {
                renderKeyValueRow(ctrl->tr(L"缓存写入", L"Cache Write"), formatExactInt(ins.cache_write_tokens) + L" tok", pal, true);
              }
              renderKeyValueRow(ctrl->tr(L"总输出", L"Output"), formatExactInt(ins.output_tokens) + L" tok", pal, true);
              if (ins.reasoning_tokens > 0) {
                renderKeyValueRow(ctrl->tr(L"推理", L"Reasoning"), formatExactInt(ins.reasoning_tokens) + L" tok", pal, true);
                renderKeyValueRow(ctrl->tr(L"内容", L"Content"), formatExactInt(content_out) + L" tok", pal, true);
              }
              if (ins.cumulative_context_tokens > 0) {
                renderKeyValueRow(ctrl->tr(L"累计上下文", L"Cumulative Context"),
                                  formatExactInt(ins.cumulative_context_tokens) + L" tok", pal, true);
              }
              break;
            }

            case InspectorTab::Timing: {
              if (ins.timestamp_ms > 0) {
                const bool unix_mode = show_unix_ts.get();
                el::ui::Row(
                    el::Mod().fillMaxWidth().padding(0.f, 5.f).gapSize(12.f).alignItems(el::Align::Center),
                    [&]() {
                      el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
                      kf.size = 12.f;
                      el::ui::TextProps kp{ctrl->tr(L"开始时间", L"Started"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                      kp.fontSpec = &kf;
                      el::ui::Text(kp, el::Mod().fixedWidth(116.f));

                      const std::wstring ts_val = unix_mode ? std::to_wstring(ins.timestamp_ms)
                                                            : ctrl->formatAbsoluteDateTime(ins.timestamp_ms);
                      el::FontSpec vf = el::Tok::font(el::Tk::kFontMono);
                      vf.size = 12.f;
                      vf.tabularNums = true;
                      el::ui::TextProps vp{ts_val, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                      vp.fontSpec = &vf;
                      vp.selectable = true;
                      el::ui::Text(vp, el::Mod().growWeight(1.f));

                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                          el::ui::makeClickHandler([show_unix_ts, unix_mode]() mutable { show_unix_ts.set(!unix_mode); }),
                          [&]() {
                            el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                            bf.size = 11.f;
                            el::ui::TextProps bp{unix_mode ? ctrl->tr(L"本地时间", L"Local") : L"Unix",
                                                 el::Tk::kFontBase, el::Tk::kColorPrimary};
                            bp.fontSpec = &bf;
                            el::ui::Text(bp);
                          });
                    });
                el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
              }
              if (ins.duration_ms > 0) {
                renderKeyValueRow(ctrl->tr(L"总时长", L"Total Duration"),
                                  formatExactInt(ins.duration_ms) + L" ms", pal, true);
              }
              if (ins.ttft_ms >= 0) {
                renderKeyValueRow(ctrl->tr(L"首 token 延迟", L"TTFT"),
                                  formatExactInt(ins.ttft_ms) + L" ms", pal, true);
              }
              if (ins.decode_ms >= 0) {
                renderKeyValueRow(ctrl->tr(L"生成", L"Generation"),
                                  formatExactInt(ins.decode_ms) + L" ms", pal, true);
              }
              const int64_t gen_ms = (ins.decode_ms > 0) ? ins.decode_ms : ins.duration_ms;
              if (ins.output_tokens > 0 && gen_ms > 0) {
                const double tps = static_cast<double>(ins.output_tokens) * 1000.0 / static_cast<double>(gen_ms);
                wchar_t buf[32]{};
                std::swprintf(buf, std::size(buf), L"%.1f tok/s", tps);
                renderKeyValueRow(ctrl->tr(L"吞吐量", L"Throughput"), buf, pal, true);
              }
              break;
            }

            case InspectorTab::RawJson: {
              el::ui::CodeBlockProps cb;
              cb.code = cache->raw_w;
              cb.language = L"json";
              cb.showHeader = true;
              cb.title = ctrl->isEnglish() ? L"Raw Event JSON" : L"原始事件 JSON";
              cb.showLineNumbers = true;
              el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
              break;
            }
          }
        });
      });
    });
  });
}

}  // namespace dsh::ui
