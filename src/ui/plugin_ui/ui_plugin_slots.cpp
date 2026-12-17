#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/views/settings/chat_import_modal.h"

#include "base/utf.h"
#include "el/gfx/svg_doc.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/read_aloud_service.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <unordered_set>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept { return fnv1a64Str(s); }

constexpr uint64_t fnv1a64Wide(std::wstring_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (wchar_t ch : s) {
    const uint16_t u = static_cast<uint16_t>(ch);
    h ^= static_cast<uint64_t>(u & 0xFFu);
    h *= 1099511628211ULL;
    h ^= static_cast<uint64_t>(u >> 8);
    h *= 1099511628211ULL;
  }
  return h;
}

constexpr std::wstring_view trW(bool en, std::wstring_view zh, std::wstring_view en_s) noexcept {
  return en ? en_s : zh;
}

// 按空行封口切分后的思考段落片段（保留原始分隔空白，供逐段独立翻译与原位拼装）
struct ReasoningFragment { std::string_view text; std::string_view suffix; bool complete = false; };
bool isAsciiSpace(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool isBlankAscii(std::string_view s) noexcept { return std::all_of(s.begin(), s.end(), isAsciiSpace); }

// 计算第 max_chars 个 UTF-8 码点后的字节偏移（保证落在合法码点边界）
size_t findUtf8CharLimit(std::string_view s, size_t max_chars) noexcept {
  size_t chars = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0u) != 0x80u && chars++ == max_chars) return i;
  }
  return s.size();
}

// 匹配句末标点（中英文句号/感叹号/问号/分号），命中时返回紧随标点后的切分偏移
bool matchSentenceEndAt(std::string_view s, size_t pos, size_t& end_after) noexcept {
  const unsigned char c = static_cast<unsigned char>(s[pos]);
  if ((c == '.' || c == '!' || c == '?' || c == ';') && pos + 1 < s.size() && isAsciiSpace(s[pos + 1])) {
    end_after = pos + 1; return true;
  }
  if (pos + 3 <= s.size()) {
    const std::string_view tri = s.substr(pos, 3);
    if (tri == "\xE3\x80\x82" || tri == "\xEF\xBC\x81" || tri == "\xEF\xBC\x9F" || tri == "\xEF\xBC\x9B") {
      end_after = pos + 3; return true;
    }
  }
  return false;
}

// 单段超长（> max_chars 字符）时按 换行 -> 句末 -> 空白 -> 字符边界 依次二次切分
std::string_view splitOversizedParagraph(std::string_view remaining, size_t max_chars, std::vector<ReasoningFragment>& out) {
  while (true) {
    const size_t limit = findUtf8CharLimit(remaining, max_chars);
    if (limit >= remaining.size()) return remaining;
    const size_t min_cut = limit / 4;
    size_t cut = 0;
    if (const size_t nl = remaining.rfind('\n', limit - 1); nl != std::string_view::npos && nl >= min_cut) cut = nl;
    for (size_t p = limit; cut == 0 && p > min_cut; --p) {
      size_t end_after = 0;
      if (matchSentenceEndAt(remaining, p - 1, end_after) && end_after <= limit) cut = end_after;
    }
    for (size_t p = limit; cut == 0 && p > min_cut; --p) {
      if (remaining[p - 1] == ' ' || remaining[p - 1] == '\t') cut = p - 1;
    }
    if (cut == 0) cut = limit;
    const std::string_view head = remaining.substr(0, cut);
    remaining.remove_prefix(cut);
    size_t ws = 0;
    while (ws < remaining.size() && isAsciiSpace(remaining[ws])) ++ws;
    out.push_back({head, remaining.substr(0, ws), true});
    remaining.remove_prefix(ws);
  }
}

// 按空行（\r?\n(?:[\t ]*\r?\n)+）切分已完成段落与未封口流式尾部
std::vector<ReasoningFragment> splitReasoningFragments(std::string_view text, bool is_live, size_t max_chars = 4000u) {
  std::vector<ReasoningFragment> out;
  size_t start = 0;
  const size_t n = text.size();
  for (size_t i = 0; i < n;) {
    const size_t nl1 = (text[i] == '\r' && i + 1 < n && text[i + 1] == '\n') ? 2u : (text[i] == '\n' ? 1u : 0u);
    if (nl1 == 0) { ++i; continue; }
    size_t end = i + nl1;
    bool matched_blank = false;
    while (end < n) {
      size_t k = end;
      while (k < n && (text[k] == ' ' || text[k] == '\t')) ++k;
      const size_t nl2 = (k < n && text[k] == '\r' && k + 1 < n && text[k + 1] == '\n') ? 2u
                                                                                         : ((k < n && text[k] == '\n') ? 1u : 0u);
      if (nl2 == 0) break;
      end = k + nl2;
      matched_blank = true;
    }
    if (!matched_blank) { i += nl1; continue; }
    out.push_back({splitOversizedParagraph(text.substr(start, i - start), max_chars, out), text.substr(i, end - i), true});
    start = i = end;
  }
  out.push_back({splitOversizedParagraph(text.substr(start), max_chars, out), {}, !is_live});
  return out;
}

void emitTxt(std::wstring_view text, el::TokenId font = el::Tk::kFontBase, el::TokenId col = el::Tk::kColorTextPrimary,
             float sz = 0.f, int weight = 400, bool selectable = false, int max_lines = 0, el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  if (sz > 0.f) { fs.size = sz; fs.weight = weight; fs.lineHeight = 0.f; }
  el::ui::TextProps tp{text, font, col};
  if (sz > 0.f) tp.fontSpec = &fs;
  tp.selectable = selectable;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitBtn(std::wstring_view label, std::function<void()> onClick,
             el::ui::ButtonType type = el::ui::ButtonType::Default, bool disabled = false) {
  el::ui::ButtonProps b;
  b.label = label; b.size = el::ControlSize::Sm; b.type = type; b.disabled = disabled; b.onClick = std::move(onClick);
  el::ui::Button(b);
}

template <typename Fn>
auto onTap(Fn&& fn) {
  return [f = std::forward<Fn>(fn)](el::Event& ev) mutable -> bool {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    f();
    return true;
  };
}

el::Modifier surfaceCardMod(const DshPalette& pal, float py = 8.f, float gap = 4.f) {
  return el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f)
      .radius(10.f).padding(12.f, py).gapSize(gap);
}

void emitCircleBtn(float sz, el::Color bg, el::EventFn on_click, el::Slot content) {
  el::ui::Box(el::Mod().fixedWidth(sz).fixedHeight(sz).background(bg).radius(999.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              std::move(on_click), std::move(content));
}

void paintInlineSvg(const char* key, std::string_view xml, float size, el::Color color) {
  el::ui::PaintBoxProps pb;
  pb.paint = [key, xml, color](el::Canvas& cv, const el::Rect& r) {
    static std::unordered_map<std::string, el::SvgDocument> docs;
    auto it = docs.find(key);
    if (it == docs.end()) {
      el::SvgDocument doc;
      el::SvgDocument::parse(xml, &doc);
      it = docs.emplace(key, std::move(doc)).first;
    }
    it->second.paint(cv, r, color, true);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

thread_local std::string tls_asst_action_msg_id;
thread_local float tls_asst_action_body_fs = 14.f;

struct VoiceFeedback { bool visible = false; std::wstring text; std::string code; };
struct VoiceRecordAnchor { std::string session_id; std::wstring draft_snapshot; int caret_pos = -1; };
struct ErrCopy { std::string_view code; const wchar_t* zh; const wchar_t* en; };

std::wstring lookupErrCopy(const ErrCopy* tbl, size_t n, bool en, std::string_view code,
                           std::string_view fallback, const wchar_t* def_zh, const wchar_t* def_en) {
  for (size_t i = 0; i < n; ++i) {
    if (tbl[i].code == code) return std::wstring(trW(en, tbl[i].zh, tbl[i].en));
  }
  return fallback.empty() ? std::wstring(trW(en, def_zh, def_en)) : utf::utf8ToWide(fallback);
}

std::wstring localizeVoiceError(bool en, std::string_view code, std::string_view fallback) {
  static constexpr ErrCopy kTbl[] = {
      {"sign-in-required", L"DeepSeek 登录已失效，请重新登录", L"DeepSeek sign-in required"},
      {"api-key-invalid", L"DeepSeek API Key 无效，请在模型设置中检查", L"Invalid DeepSeek API key"},
      {"quota-exceeded", L"DeepSeek 余额不足，请充值或切换端点", L"Insufficient DeepSeek balance"},
      {"rate-limited", L"请求过于频繁，请稍后重试", L"Too many requests, try again later"},
      {"service-unavailable", L"语音识别服务暂不可用", L"Speech recognition temporarily unavailable"},
      {"network-error", L"网络异常，请稍后重试", L"Network error, try again"},
      {"timeout", L"识别超时，请重试", L"Recognition timed out"},
      {"invalid-audio", L"录音过短或格式不受支持", L"Recording too short or unsupported"},
      {"audio-too-short", L"录音时长过短，请重试", L"Recording too short, try again"},
      {"empty-transcript", L"未识别到语音", L"No speech recognized"},
      {"mic-open-failed", L"未检测到可用麦克风输入设备", L"No microphone input device available"},
      {"no-asr-endpoint", L"请先配置语音转写端点", L"Configure ASR endpoint first"},
  };
  return lookupErrCopy(kTbl, std::size(kTbl), en, code, fallback, L"语音识别失败，请重试", L"Speech recognition failed");
}

std::wstring localizeReadAloudError(bool en, std::string_view code, std::string_view fallback) {
  static constexpr ErrCopy kTbl[] = {
      {"no-text", L"这条回复没有可朗读的文字", L"This reply has no text to read aloud"},
      {"rate-limited", L"语音合成请求过于频繁，稍后再次点击朗读按钮可继续", L"Too many synthesis requests. Click Read aloud again shortly to continue"},
      {"service-unavailable", L"语音合成服务暂时不可用，稍后再次点击朗读按钮可继续", L"Speech synthesis is unavailable right now. Click Read aloud again shortly to continue"},
      {"timeout", L"语音合成超时，再次点击朗读按钮可继续", L"Speech synthesis timed out. Click Read aloud again to continue"},
      {"service-error", L"语音合成出错，再次点击朗读按钮可继续", L"Speech synthesis failed. Click Read aloud again to continue"},
      {"network-error", L"网络异常，再次点击朗读按钮可继续", L"Network error. Click Read aloud again to continue"},
      {"sign-in-required", L"朗读需要登录 DeepSeek 账号或配置 API Key", L"Reading aloud requires a DeepSeek account sign-in or an API key"},
      {"api-key-invalid", L"DeepSeek API Key 无效，请在模型设置中更换", L"The DeepSeek API key is invalid. Replace it in model settings"},
      {"quota-exceeded", L"DeepSeek 账户余额不足，无法继续朗读", L"Your DeepSeek balance is too low to continue reading"},
      {"text-rejected", L"这段内容无法朗读", L"This content cannot be read aloud"},
  };
  return lookupErrCopy(kTbl, std::size(kTbl), en, code, fallback,
                       L"朗读中断，再次点击朗读按钮可继续", L"Reading was interrupted. Click Read aloud again to continue");
}

}  // namespace

ScopedAssistantActionContext::ScopedAssistantActionContext(std::string_view message_id, float body_fs) noexcept
    : prev_msg_id_(std::move(tls_asst_action_msg_id)), prev_body_fs_(tls_asst_action_body_fs) {
  tls_asst_action_msg_id.assign(message_id);
  tls_asst_action_body_fs = body_fs;
}

ScopedAssistantActionContext::~ScopedAssistantActionContext() noexcept {
  tls_asst_action_msg_id = std::move(prev_msg_id_);
  tls_asst_action_body_fs = prev_body_fs_;
}

void renderAssistantReadAloudAction(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                                    std::string_view session_id, std::string_view message_id,
                                    std::string_view markdown_text, float btn_sz, float ic_sz) {
  if (!ctrl || !ctrl->pluginManager().isActive("read-aloud") || markdown_text.empty()) return;
  auto svc = ctrl->pluginManager().services().get<plugin::ReadAloudService>();
  if (!svc) return;

  el::ui::Key(fnv1a64("read_aloud_act:" + std::string(message_id)), [&]() {
    auto seen_err = el::ui::UseState(std::string{});
    const auto snap = svc->snapshot();
    const bool match = !snap.sampling && snap.session_id == session_id && snap.message_id == message_id;
    const bool loading = match && snap.phase == plugin::ReadAloudPhase::Loading;
    const bool playing = match && snap.phase == plugin::ReadAloudPhase::Playing;

    if (match && snap.phase == plugin::ReadAloudPhase::Error) {
      const std::string ek = snap.error_code + "|" + snap.error_message + "|" + std::to_string(snap.current_segment);
      if (seen_err.peek() != ek) {
        seen_err.mutate() = ek;
        std::wstring msg = localizeReadAloudError(ctrl->isEnglish(), snap.error_code, snap.error_message);
        el::postDelayed(0.0, [ctrl, msg = std::move(msg)]() mutable { ctrl->showBanner(std::move(msg)); });
      }
    } else if (!seen_err.peek().empty()) {
      seen_err.mutate().clear();
    }

    static constexpr std::string_view kSpeakerSvg =
        R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round"><polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"/><path d="M15.54 8.46a5 5 0 0 1 0 7.07"/><path d="M19.07 4.93a10 10 0 0 1 0 14.14"/></svg>)";
    renderDshTooltip(
        (loading || playing) ? ctrl->tr(L"停止朗读", L"Stop reading") : ctrl->tr(L"朗读", L"Read aloud"),
        el::Placement::BelowCenter, [&]() {
          renderSmallIconBtn(btn_sz, [&]() {
            // 无条件分配 PaintTick Hook，避免朗读状态切换时触发条件 Hook 违规
            auto tick = usePaintTick();
            if (!loading && !playing) { paintInlineSvg("read_aloud_speaker", kSpeakerSvg, ic_sz, pal.text_tertiary); return; }
            el::ui::PaintBoxProps pb;
            pb.paint = [loading, tick, col = pal.accent](el::Canvas& cv, const el::Rect& r) {
              const bool reduced = el::isReducedMotion();
              const double t = reduced ? 0.0 : (el::animationNowMs() * 0.001);
              const float bw = loading ? 2.6f : 2.2f, gap = 2.4f;
              const float x0 = r.x + (r.w - (3.f * bw + 2.f * gap)) * 0.5f;
              static constexpr float kStatic[3] = {0.48f, 0.92f, 0.62f};
              for (int i = 0; i < 3; ++i) {
                if (loading) {
                  const float a = reduced ? 0.65f : (0.30f + 0.70f * (0.5f + 0.5f * std::sin(static_cast<float>(t * 6.0 - i * 1.1))));
                  cv.fillRoundRect(el::Rect{x0 + i * (bw + gap), r.y + (r.h - bw) * 0.5f, bw, bw}, bw * 0.5f, col.withAlpha(a));
                } else {
                  const float amp = reduced ? kStatic[i] : (0.28f + 0.72f * std::abs(std::sin(static_cast<float>(t * 7.2 + i * 1.35))));
                  const float bh = std::max(3.5f, (r.h - 2.f) * amp);
                  cv.fillRoundRect(el::Rect{x0 + i * (bw + gap), r.y + (r.h - bh) * 0.5f, bw, bh}, 1.1f, col);
                }
              }
              if (!reduced) schedulePaintTick(tick, r, 2.f, 1.0 / 30.0);
            };
            el::ui::PaintBox(pb, el::Mod().fixedWidth(ic_sz).fixedHeight(ic_sz));
          }, [svc, sid = std::string(session_id), mid = std::string(message_id), md = std::string(markdown_text)]() {
            svc->toggleReadMessage(sid, mid, md);
          }, loading || playing);
        }, {}, 350);
  });
}

bool UiPluginHost::renderToolMetaCard(const ChatDisplayItem& item, const DshPalette& pal) {
  if (!item.hasToolMeta()) return false;
  if (item.tool_card_type.empty() &&
      item.tool_meta_json.find("\"cardType\"") == std::string::npos &&
      item.tool_meta_json.find("\"timeline\"") == std::string::npos) {
    return false;
  }
  const nlohmann::json m = item.parseToolMeta();
  if (!m.is_object() || m.empty()) return false;
  const bool en = bridge_.isEnglish();
  const std::string ctype = item.tool_card_type.empty() ? safeJsonStr(m, "cardType") : item.tool_card_type;
  if (ctype.empty() && !(m.contains("timeline") && m["timeline"].is_object())) return false;

  auto emitMetaCard = [&](std::wstring_view headline, std::wstring_view detail, el::TokenId det_font = el::Tk::kFontBase) {
    el::ui::Column(surfaceCardMod(pal), [&]() {
      emitTxt(headline, el::Tk::kFontMono, el::Tk::kColorPrimary);
      if (!detail.empty()) emitTxt(detail, det_font, el::Tk::kColorTextSecondary, 0.f, 400, true);
    });
  };

  if (ctype == "subagent") {
    const std::wstring cid = utf::utf8ToWide(safeJsonStr(m, "childSessionId"));
    const std::wstring hdr = std::wstring(trW(en, L"子智能体 [", L"Subagent [")) + utf::utf8ToWide(safeJsonStr(m, "role", "Subagent")) + L"]" +
                             std::wstring(safeJsonBool(m, "forked", false) ? trW(en, L" · 继承前缀缓存", L" · Forked prefix") : trW(en, L" · 独立会话", L" · Fresh session")) +
                             (cid.empty() ? L"" : (L" (" + cid + L")"));
    const std::wstring out_w = utf::utf8ToWide(utf::capUtf8Prefix(item.tool_output_utf8, 4500));
    emitMetaCard(hdr, std::wstring_view(out_w).substr(0, std::min<size_t>(out_w.size(), 1500)));
    return true;
  }
  const nlohmann::json* ws_arr = nullptr;
  if (ctype == "web_search") {
    if (m.contains("sources") && m["sources"].is_array() && !m["sources"].empty()) ws_arr = &m["sources"];
    else if (m.contains("results") && m["results"].is_array() && !m["results"].empty()) ws_arr = &m["results"];
  }
  if (ws_arr != nullptr) {
    el::ui::Column(surfaceCardMod(pal), [&]() {
      size_t ridx = 0;
      for (const auto& r : *ws_arr) {
        if (!r.is_object()) continue;
        const std::string title = safeJsonStr(r, "title");
        const std::string url = safeJsonStr(r, "url");
        el::ui::Key(ridx++, [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(1.f), [&]() {
            emitTxt(utf::utf8ToWide(title.empty() ? url : title), el::Tk::kFontBase, el::Tk::kColorPrimary, 12.5f, 600);
            emitTxt(utf::utf8ToWide(url), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.f, 400, false, 1);
          });
        });
      }
    });
    return true;
  }
  if (ctype == "worktree") {
    el::ui::Row(surfaceCardMod(pal, 8.f, 8.f).alignItems(el::Align::Center), [&]() {
      emitTxt(L"⎇ " + utf::utf8ToWide(safeJsonStr(m, "branch")), el::Tk::kFontMono, el::Tk::kColorPrimary);
      emitTxt(utf::utf8ToWide(safeJsonStr(m, "path")), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 0.f, 400, false, 1, el::Mod().growWeight(1.f));
    });
    return true;
  }
  if (ctype == "timeline" || ctype == "timeline_report" || (m.contains("timeline") && m["timeline"].is_object())) {
    return renderTimelineTaskCard(bridge_, mgr_ ? mgr_->services().get<plugin::TimelineService>() : nullptr, item, pal, &m);
  }
  if (ctype == "ralph") {
    const std::wstring st = utf::utf8ToWide(safeJsonStr(m, "status", "complete")), sum = utf::utf8ToWide(safeJsonStr(m, "summary"));
    const int rounds = static_cast<int>(safeJsonInt(m, "roundsStarted", 1));
    emitMetaCard(en ? (L"Ralph Loop [" + st + L" · " + std::to_wstring(rounds) + L" rounds]")
                    : (L"Ralph 循环 [" + st + L" · " + std::to_wstring(rounds) + L" 轮]"),
                 std::wstring_view(sum).substr(0, std::min<size_t>(sum.size(), 1200)));
    return true;
  }
  if (ctype == "browser_screenshot") {
    const int w = static_cast<int>(safeJsonInt(m, "width", 0)), h = static_cast<int>(safeJsonInt(m, "height", 0));
    std::wstring hdr(trW(en, L"内置浏览器截屏", L"Browser Screenshot"));
    if (w > 0 && h > 0) hdr += L" · " + std::to_wstring(w) + L"×" + std::to_wstring(h);
    if (safeJsonBool(m, "fullPage", false)) hdr += std::wstring(trW(en, L" · 整页", L" · Full page"));
    emitMetaCard(hdr, utf::utf8ToWide(safeJsonStr(m, "url")), el::Tk::kFontMono);
    return true;
  }
  // 外部插件自定义工具卡片（结构化原生声明卡 plugin_card 或嵌入式 WebView 卡 plugin_webview）
  if (ctype == "plugin_card") {
    const std::string pid = safeJsonStr(m, "pluginId");
    const std::wstring title = utf::utf8ToWide(safeJsonStr(m, "title", "Plugin Result"));
    const std::wstring subtitle = utf::utf8ToWide(safeJsonStr(m, "subtitle"));
    const std::wstring summary = utf::utf8ToWide(safeJsonStr(m, "summary"));
    // 独立 Key 隔离 plugin_card 及其动态动作按钮，防止按钮数量变动偏移同组后续组件的 Hook 槽位
    el::ui::Key(0x504341524400ULL, [&]() {
      el::ui::Column(surfaceCardMod(pal, 9.f, 6.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          if (const std::string ic = safeJsonStr(m, "icon"); !ic.empty()) renderPluginSemanticIcon(ic, 14.f, pal.accent);
          emitTxt(title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 600, false, 1, el::Mod().growWeight(1.f));
          if (const std::string badge = safeJsonStr(m, "badge"); !badge.empty()) {
            el::ui::Box(el::Mod().padding(6.f, 1.f).background(pal.accent_soft).radius(6.f), [&]() {
              emitTxt(utf::utf8ToWide(badge), el::Tk::kFontBase, el::Tk::kColorPrimary, 11.f, 600);
            });
          }
        });
        if (!subtitle.empty()) emitTxt(subtitle, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f, 400);
        if (!summary.empty()) emitTxt(summary, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.5f, 400, true);
        if (m.contains("fields") && m["fields"].is_array()) {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(3.f), [&]() {
            size_t fi = 0;
            for (const auto& f : m["fields"]) {
              if (!f.is_object() || fi >= 16) break;
              el::ui::Key(fi++, [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  emitTxt(utf::utf8ToWide(safeJsonStr(f, "label")), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 12.f, 500, false, 1, el::Mod().fixedWidth(112.f));
                  emitTxt(utf::utf8ToWide(safeJsonStr(f, "value")), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 12.f, 400, true, 0, el::Mod().growWeight(1.f));
                });
              });
            }
          });
        }
        if (!pid.empty() && m.contains("actions") && m["actions"].is_array() && !m["actions"].empty()) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).justifyContent(el::Justify::End), [&]() {
            size_t ai = 0;
            for (const auto& act : m["actions"]) {
              if (!act.is_object()) continue;
              std::string aid = safeJsonStr(act, "actionId");
              if (aid.empty()) aid = safeJsonStr(act, "id");
              if (aid.empty()) continue;
              const nlohmann::json pl = act.contains("payload") ? act["payload"] : nlohmann::json::object();
              el::ui::Key(fnv1a64("pc_act:" + aid) ^ static_cast<uint64_t>(ai++), [&]() {
                emitBtn(utf::utf8ToWide(safeJsonStr(act, "label", aid)), [this, pid, aid, pl, call_id = item.call_id]() {
                  nlohmann::json body = pl.is_object() ? pl : nlohmann::json::object();
                  body["callId"] = call_id;
                  dispatchSlotAction(pid, "chat.tool_cards", aid, body);
                });
              });
            }
          });
        }
      });
    });
    return true;
  }
  if (ctype == "plugin_webview" && ui_gateway_) {
    const std::string pid = safeJsonStr(m, "pluginId");
    const std::string entry = safeJsonStr(m, "entry", "index.html");
    const float h = static_cast<float>(std::clamp<int64_t>(safeJsonInt(m, "height", 260), 120, 640));
    if (!pid.empty() && ui_gateway_->ensureStarted()) {
      ui_gateway_->updateUiContext(pal, bridge_.isDarkTheme(), en);
      std::string url = ui_gateway_->pageUrl(pid, entry);
      if (!item.call_id.empty()) {
        url += (url.find('?') == std::string::npos ? "?callId=" : "&callId=") + item.call_id;
      }
      el::ui::Key(fnv1a64("ptc_wv:" + pid + ":" + item.call_id), [&]() {
        auto wv_ctrl = el::ui::UseMemo<std::shared_ptr<el::ui::WebViewController>>(
            1u, []() { return el::ui::WebViewController::create(); });
        const std::wstring url_w = utf::utf8ToWide(url);
        el::ui::NativeWebViewProps wp;
        wp.url = url_w; wp.controller = wv_ctrl;
        // DirectComposition 合成模式支持浮层/弹窗直接叠绘在活网页上方；仅回退 HWND 模式时主动避让模态弹窗
        wp.visible = (wv_ctrl && wv_ctrl->isCompositionMode()) || !bridge_.isModalObscuringWebView();
        wp.showToolbar = false; wp.airspaceAutoHide = true; wp.cornerRadius = 10.f; wp.scrollToContainer = true;
        wp.onNewWindowRequested = [this](const std::wstring& u) { bridge_.openLink(u); };
        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(h).radius(10.f).border(pal.border_card, 1.f));
      });
      return true;
    }
  }
  return false;
}

// 原位接管展开思考块：按空行分段流式翻译与原位缓存拼装，支持「查看原文 / 查看译文」无缝切换
bool UiPluginHost::renderReasoningBody(const ChatDisplayItem& item, const DshPalette& pal, float body_fs) {
  if (!mgr_ || !mgr_->isActive("cot-translation") || item.body.empty()) return false;
  auto svc = mgr_->services().get<plugin::CotTranslationService>();
  if (!svc) return false;

  const std::string& sid = bridge_.activeSessionId();
  const uint64_t gen = bridge_.chatViewGeneration();
  const bool hydrated_ready = ensureCotHydratedAsync(sid, gen);
  const uint64_t scoped_id = fnv1a64(sid) ^ (item.stable_id * 0x9E3779B97F4A7C15ULL);

  el::ui::Key(scoped_id ^ fnv1a64("cot_reasoning_body"), [&]() {
    struct ReasoningMemo {
      bool valid = false, show_original = false, is_live = false, en = false, hydrated_ready = false, any_busy = false;
      size_t body_size = 0, translated_count = 0;
      uint64_t body_hash = 0, plugin_gen = 0, retry_rev = 0, failed_frag_id = 0;
      std::optional<std::string> first_err;
      std::string failed_frag_text;
      std::wstring translated_md;
    };

    auto show_original = el::ui::UseState(false);
    auto retry_rev = el::ui::UseState<uint64_t>(0u);
    auto memo_st = el::ui::UseState(ReasoningMemo{});

    const bool en = bridge_.isEnglish(), is_live = !item.tool_done, want_orig = show_original.get();
    const uint64_t cur_retry = retry_rev.get(), plugin_gen = chatPluginUiGeneration();
    const size_t body_size = item.body.size();
    const uint64_t body_hash = fnv1a64Wide(item.body);

    // 仅在思考正文、翻译代际、原文开关或水合状态变化时重做分片查找与宽串拼装，空闲帧直接复用缓存结果
    const auto& cur_memo = memo_st.peek();
    const bool cache_hit = cur_memo.valid && cur_memo.body_size == body_size && cur_memo.body_hash == body_hash &&
                           cur_memo.plugin_gen == plugin_gen && cur_memo.retry_rev == cur_retry &&
                           cur_memo.show_original == want_orig && cur_memo.is_live == is_live &&
                           cur_memo.en == en && cur_memo.hydrated_ready == hydrated_ready;

    if (!cache_hit) {
      ReasoningMemo next;
      next.valid = true; next.body_size = body_size; next.body_hash = body_hash;
      next.plugin_gen = plugin_gen; next.retry_rev = cur_retry;
      next.show_original = want_orig; next.is_live = is_live; next.en = en; next.hydrated_ready = hydrated_ready;

      const std::string raw_u8 = utf::wideToUtf8(item.body);
      const auto fragments = splitReasoningFragments(raw_u8, is_live, 4000u);
      const uint64_t sid_hash = fnv1a64(sid) ^ (en ? 0x5555555555555555ULL : 0ULL);
      std::string assembled_u8;
      assembled_u8.reserve(raw_u8.size() + 64u);

      size_t first_pending_idx = SIZE_MAX;
      uint64_t first_pending_id = 0;

      for (size_t idx = 0; idx < fragments.size(); ++idx) {
        const auto& frag = fragments[idx];
        if (!frag.complete || isBlankAscii(frag.text)) {
          assembled_u8.append(frag.text).append(frag.suffix);
          continue;
        }
        // 每段基于会话与段落原文独立哈希，确保流式封口段在进入完成态后直接命中缓存不重发请求
        const uint64_t frag_id = sid_hash ^ (fnv1a64(frag.text) * 0x9E3779B97F4A7C15ULL);
        if (const auto hit = svc->findCachedForText(sid, frag_id, frag.text, en); hit.has_value()) {
          ++next.translated_count;
          assembled_u8.append(*hit).append(frag.suffix);
          continue;
        }
        assembled_u8.append(frag.text).append(frag.suffix);
        if (svc->isTranslating(frag_id)) {
          next.any_busy = true;
        } else if (const auto err = svc->lastError(frag_id); err.has_value()) {
          if (!next.first_err.has_value()) {
            next.first_err = err; next.failed_frag_id = frag_id; next.failed_frag_text.assign(frag.text);
          }
        } else if (first_pending_idx == SIZE_MAX) {
          first_pending_idx = idx; first_pending_id = frag_id;
        }
      }

      // 串行逐段派发首个未缓存的已完成段落，失败暂停等待手动重试
      if (hydrated_ready && !want_orig && !next.any_busy && !next.first_err.has_value() && first_pending_idx != SIZE_MAX) {
        svc->translateForSessionAsync(sid, first_pending_id, std::string(fragments[first_pending_idx].text), en);
        next.any_busy = true;
      }

      if (!want_orig && next.translated_count > 0) next.translated_md = utf::utf8ToWide(assembled_u8);
      memo_st.mutate() = std::move(next);
    }

    const auto& m = memo_st.peek();
    const bool all_failed = m.first_err.has_value() && m.translated_count == 0;
    const bool effective_original = want_orig || all_failed;

    el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
      el::ui::Key(fnv1a64("cot:hdr"), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().minSize(0.f, 20.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::Key(fnv1a64("cot:toggle"), [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center)
                    .cursorShape(all_failed ? el::CursorShape::Arrow : el::CursorShape::Hand).opacity(all_failed ? 0.5f : 1.f),
                pal.bg_subtle, all_failed ? pal.bg_subtle : pal.bg_hover, 5.f, pal.border_hairline, 1.f,
                [show_original, all_failed](el::Event& ev) mutable {
                  if (all_failed || ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                  show_original.set(!show_original.peek()); ev.stop(); return true;
                }, [&]() {
                  emitTxt(effective_original ? trW(en, L"查看译文", L"View translation") : trW(en, L"查看原文", L"View original"),
                          el::Tk::kFontBase, all_failed ? el::Tk::kColorTextDisabled : el::Tk::kColorPrimary, 11.5f, 500);
                });
          });
          if (m.any_busy) {
            el::ui::Key(fnv1a64("cot:busy"), [&]() {
              el::ui::TextShimmerProps sh; sh.text = trW(en, L"翻译中…", L"Translating…"); sh.active = true;
              el::ui::TextShimmer(sh);
            });
          } else if (m.first_err.has_value()) {
            el::ui::Key(fnv1a64("cot:err"), [&]() {
              el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
                emitTxt(std::wstring(trW(en, L"翻译失败：", L"Translation failed: ")) + utf::utf8ToWide(*m.first_err),
                        el::Tk::kFontBase, el::Tk::kColorDanger, 11.5f, 400, false, 1, el::Mod().growWeight(1.f));
                emitBtn(trW(en, L"重试", L"Retry"), [svc, sid, fid = m.failed_frag_id, ftxt = m.failed_frag_text, en, retry_rev]() mutable {
                  svc->retry(sid, fid, ftxt, en);
                  if (retry_rev.valid()) retry_rev.set(retry_rev.peek() + 1u);
                }, el::ui::ButtonType::Text);
              });
            });
          }
        });
      });
      el::ui::Key(fnv1a64("cot:md"), [&]() {
        const std::wstring_view md_w =
            (!effective_original && m.translated_count > 0) ? std::wstring_view(m.translated_md) : std::wstring_view(item.body);
        const float secondary_fs = std::min(body_fs - 1.f, std::max(13.f, body_fs - 2.f));
        el::ui::MarkdownProps mp;
        mp.markdown = md_w; mp.fontSize = secondary_fs; mp.lineHeightScale = (20.f + (secondary_fs - 13.f)) / std::max(9.f, secondary_fs);
        mp.blockGap = 4.f; mp.compact = true; mp.codeThemeLight = L"dsh-compact-light"; mp.codeThemeDark = L"dsh-compact-dark";
        if (is_live) { mp.streaming = true; mp.enableAnimate = true; mp.showStreamingCaret = false; mp.streamingAutoClose = true; mp.animateBlockEnter = false; }
        mp.selectable = true; mp.enableGfm = true; mp.enableLatex = true;
        mp.locale = en ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
        mp.onLinkClick = [alive = std::weak_ptr<AliveGuard>(alive_guard_)](std::wstring_view url) {
          if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) g->bridge->openLink(url);
        };
        el::ui::Markdown(mp, el::Mod().fillMaxWidth());
      });
    });
  });
  return true;
}

void UiPluginHost::renderReasoningTranslationSlot(const ChatDisplayItem& item, const DshPalette& pal, float body_fs) { (void)renderReasoningBody(item, pal, body_fs); }

// Welcome Hero 顶栏「工作树」新会话隔离胶囊：未入工作树时弹出基线分支与自定义命名浮层，已入时一键退出
void UiPluginHost::renderHeroWorktreeSlot(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("forge") || !ctrl) return;
  const std::string ws = ctrl->activeWorkspaceUtf8();
  if (ws.empty() || ctrl->isActiveWorkspaceRemote() || ws.starts_with("ssh://")) return;
  auto wt_svc = mgr_->services().get<plugin::WorktreeService>();
  if (!wt_svc) return;

  el::ui::Key(fnv1a64("hero:worktree_toggle"), [&]() {
    struct BranchListState { bool loading = false; std::string error; std::vector<plugin::WorktreeBranchOption> items; };
    auto pop_open = el::ui::UseState(false);
    auto branches = el::ui::UseState(BranchListState{});
    auto selected_base = el::ui::UseState(std::string{});
    auto custom_name = el::ui::UseState(std::wstring{});
    auto seen_ws = el::ui::UseState(std::string{});
    if (seen_ws.peek() != ws) {
      seen_ws.mutate() = ws; pop_open.mutate() = false; branches.mutate() = BranchListState{};
      selected_base.mutate().clear(); custom_name.mutate().clear();
    }

    const auto wt_snap = wt_svc->snapshot();
    auto hero_it = wt_snap->by_session.find("__hero_new_session__");
    const bool svc_active = (hero_it != wt_snap->by_session.end() && hero_it->second.worktree_path == ws);
    const bool ctrl_active = ctrl->isHeroWorktreeEnabled();
    const bool active = ctrl_active || svc_active;
    const bool busy = ctrl->isHeroWorktreeBusy() || wt_snap->busy;
    const bool en = ctrl->isEnglish();
    const std::string branch = !ctrl->heroWorktreeBranch().empty()
                                   ? ctrl->heroWorktreeBranch()
                                   : (svc_active ? hero_it->second.branch : std::string{});
    const std::wstring label = busy ? std::wstring(trW(en, L"创建中…", L"Creating…"))
                                    : (active && !branch.empty() ? utf::utf8ToWide(branch) : std::wstring(trW(en, L"工作树", L"Worktree")));
    const std::wstring tip(active ? trW(en, L"已进入隔离工作树，点击返回主仓库", L"Isolated worktree active · click to return to main repo")
                                  : trW(en, L"选择基线分支并在独立 Git 工作树中开启新会话", L"Choose base branch & create an isolated Git worktree"));
    if (active && pop_open.peek()) pop_open.mutate() = false;

    auto renderTriggerBtn = [&](el::EventFn on_click) {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedHeight(28.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center)
              .cursorShape(busy ? el::CursorShape::Arrow : el::CursorShape::Hand),
          active ? pal.bg_preview_badge : el::Color(0u),
          active ? pal.bg_preview_badge.mix(pal.accent, 0.10f) : pal.bg_hover,
          8.f, el::Color(0u), 0.f, std::move(on_click), [&]() {
            renderDshIcon(DshIcon::GitFork, 14.5f, active ? pal.accent : pal.text_secondary);
            emitTxt(label, active && !branch.empty() ? el::Tk::kFontMono : el::Tk::kFontBase,
                    active ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary,
                    active && !branch.empty() ? 12.f : 13.f, 500, false, 1, el::Mod().maxSize(180.f, 20.f));
          });
    };

    if (active) {
      el::ui::Key(fnv1a64("hero:wt_active"), [&]() {
        const std::string fb_repo = svc_active ? hero_it->second.repo_root : std::string{};
        renderDshTooltip(tip, el::Placement::BelowCenter, [&]() {
          renderTriggerBtn([ctrl, wt_svc, busy, ctrl_active, fb_repo](el::Event& ev) {
            if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
            if (!busy) {
              if (ctrl_active) ctrl->toggleHeroWorktree();
              else {
                std::weak_ptr<AppController> wctrl = ctrl;
                wt_svc->exitWorktreeAsync("__hero_new_session__", [wctrl, fb_repo](Result<plugin::WorktreeBindingInfo> r) {
                  if (auto c = wctrl.lock()) static_cast<IUiHostBridge&>(*c).postUi([c, fb_repo, r = std::move(r)]() {
                    const std::string t = (r && !r.value().repo_root.empty()) ? r.value().repo_root : fb_repo;
                    if (!t.empty()) c->onWorktreeRootChanged(t);
                  });
                });
              }
            }
            ev.stop(); return true;
          });
        }, {}, 400);
      });
      return;
    }

    const bool is_open = pop_open.get();
    el::ui::PopoverProps pop;
    pop.open = &is_open; pop.placement = el::Placement::BelowStart; pop.width = 304.f;
    pop.showArrow = false; pop.autoClose = true; pop.menuSurface = true;
    pop.radius = 10.f; pop.paddingX = 12.f; pop.paddingY = 10.f;
    pop.onOpenChange = [pop_open](bool next) mutable { if (pop_open.valid()) pop_open.set(next); };

    auto openMenu = [ctrl, wt_svc, ws, pop_open, branches, selected_base, custom_name, seen_ws]() mutable {
      if (pop_open.peek()) { pop_open.set(false); return; }
      pop_open.set(true); custom_name.set(L""); branches.set(BranchListState{true, {}, {}});
      std::weak_ptr<AppController> wctrl = ctrl;
      wt_svc->listCandidateBranchesAsync(ws, [wctrl, branches, selected_base, seen_ws, req_ws = ws](
          Result<std::vector<plugin::WorktreeBranchOption>> res) mutable {
        if (auto c = wctrl.lock()) static_cast<IUiHostBridge&>(*c).postUi([branches, selected_base, seen_ws, req_ws, r = std::move(res)]() mutable {
          // 校验回调仍对应当前工作区，避免切换工作区后过期分支列表覆盖新状态
          if (!branches.valid() || !seen_ws.valid() || seen_ws.peek() != req_ws) return;
          if (!r) { branches.set(BranchListState{false, r.error().message, {}}); return; }
          BranchListState st{false, {}, std::move(r.value())};
          if (!st.items.empty() && selected_base.valid()) selected_base.set(st.items.front().name);
          branches.set(std::move(st));
        });
      });
    };

    auto submitCreate = [ctrl, pop_open, selected_base, custom_name]() mutable {
      std::string slug = utf::wideToUtf8(custom_name.peek());
      while (!slug.empty() && isAsciiSpace(slug.front())) slug.erase(slug.begin());
      while (!slug.empty() && isAsciiSpace(slug.back())) slug.pop_back();
      if (ctrl->worktreeUseBranchPrefix() && !slug.empty() && !slug.starts_with("dsh/")) slug = "dsh/" + slug;
      const std::string base = selected_base.peek();
      pop_open.set(false);
      ctrl->createHeroWorktreeWithOptionsAsync(base, slug);
    };

    el::ui::Key(fnv1a64("hero:wt_idle"), [&]() {
    el::ui::Popover(pop, [&]() {
      renderDshTooltip(tip, el::Placement::BelowCenter, [&]() {
        renderTriggerBtn([busy, openMenu](el::Event& ev) mutable {
          if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
          if (!busy) openMenu();
          ev.stop(); return true;
        });
      }, {}, 400);
    }, [&]() {
      const auto br_st = branches.get();
      const std::string cur_sel = selected_base.get();
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
        emitTxt(trW(en, L"新建隔离工作树", L"Create Isolated Worktree"), el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 600);
        emitTxt(trW(en, L"基线分支", L"Base branch"), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500);
        // 分支列表的加载/报错/空态文本全部加 Key，与下方带 Key 的 Scroll 保持同等节点序，防止加载完成时重建 Input 丢焦点
        if (br_st.loading) {
          el::ui::Key(fnv1a64("hero_br:loading"), [&]() {
            emitTxt(trW(en, L"正在读取分支列表…", L"Loading branches…"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 12.f);
          });
        } else if (!br_st.error.empty()) {
          el::ui::Key(fnv1a64("hero_br:error"), [&]() {
            emitTxt(utf::utf8ToWide(br_st.error), el::Tk::kFontBase, el::Tk::kColorDanger, 11.5f);
          });
        } else if (br_st.items.empty()) {
          el::ui::Key(fnv1a64("hero_br:empty"), [&]() {
            emitTxt(trW(en, L"当前仓库暂无可选分支（将基于 HEAD 创建）", L"No branches found (defaults to HEAD)"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.5f);
          });
        } else {
          renderBoundedScrollContainer(144.f, true, pal.bg_subtle, 6.f, 4.f, 2.f, [&]() {
            size_t bi = 0;
            for (const auto& opt : br_st.items) {
              const bool sel = (cur_sel == opt.name);
              el::ui::Key(fnv1a64("hero_br:" + opt.name) ^ bi++, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(26.f).padding(8.f, 0.f).gapSize(6.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    sel ? pal.bg_active : el::Color(0u), pal.bg_hover, 6.f,
                    sel ? pal.accent.withAlpha(0.45f) : el::Color(0u), sel ? 0.5f : 0.f,
                    onTap([selected_base, nm = opt.name]() mutable { selected_base.set(nm); }), [&]() {
                      std::wstring lbl = utf::utf8ToWide(opt.name);
                      if (opt.is_current) lbl += trW(en, L"（当前）", L" (current)");
                      emitTxt(lbl, el::Tk::kFontMono, sel ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary, 11.5f, sel ? 600 : 400, false, 1, el::Mod().growWeight(1.f));
                      if (opt.is_remote) emitTxt(trW(en, L"远程", L"remote"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 10.5f);
                    });
              });
            }
          });
        }
        emitTxt(trW(en, L"自定义分支名（可选）", L"Custom branch name (optional)"), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500);
        el::ui::InputProps nin;
        nin.value = custom_name.get(); nin.size = el::ControlSize::Sm;
        nin.placeholder = trW(en, L"留空自动命名，如 feat/login", L"Leave blank to auto-name, e.g. feat/login");
        nin.onChange = [custom_name](std::wstring v) mutable { custom_name.set(std::move(v)); };
        nin.onSubmit = submitCreate;
        el::ui::Input(nin, el::Mod().fillMaxWidth());
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).justifyContent(el::Justify::End), [&]() {
          emitBtn(trW(en, L"取消", L"Cancel"), [pop_open]() mutable { pop_open.set(false); });
          emitBtn(trW(en, L"创建工作树", L"Create Worktree"), submitCreate, el::ui::ButtonType::Primary, busy || !br_st.error.empty());
        });
      });
    });
    });
  });
}

void UiPluginHost::renderComposerTopDockSlot(const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("timeline")) return;
  auto svc = mgr_->services().get<plugin::TimelineService>();
  const std::string& sid = bridge_.activeSessionId();
  if (!svc || sid.empty()) return;
  const auto snap = svc->snapshot();
  if (auto it = snap->by_session.find(sid); it != snap->by_session.end() && !it->second.trees.empty()) {
    renderTimelineTaskDock(bridge_, svc, pal);
  }
}

void UiPluginHost::renderComposerLeftSlot(const DshPalette& pal) {
  if (!mgr_) return;
  const bool en = bridge_.isEnglish();

  // 1) 内置工作树分支胶囊
  if (mgr_->isActive("forge") || mgr_->isActive("worktree")) {
    if (auto svc = mgr_->services().get<plugin::WorktreeService>()) {
      const auto snap = svc->snapshot();
      if (auto it = snap->by_session.find(bridge_.activeSessionId()); it != snap->by_session.end()) {
        const bool use_forge = mgr_->isActive("forge");
        el::ui::Key(fnv1a64("plugin_composer_left"), [&]() {
          el::ui::Box(
              el::Mod().fixedHeight(28.f).background(pal.bg_preview_badge).radius(8.f).padding(8.f, 0.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              onTap([alive = std::weak_ptr<AliveGuard>(alive_guard_), use_forge, en]() {
                if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
                  g->bridge->openDockTab(use_forge ? L"forge" : L"worktree",
                                         use_forge ? trW(en, L"变更请求与工作树", L"Forge & Worktree")
                                                   : trW(en, L"工作树与 PR", L"Worktrees & PR"));
                }
              }),
              [&]() { emitTxt(L"⎇ " + utf::utf8ToWide(it->second.branch), el::Tk::kFontMono, el::Tk::kColorPrimary, 12.f, 500); });
        });
      }
    }
  }

  // 2) 外部插件声明式 + 动态 composer.actions 扩展按钮槽位（动态优先覆盖同名静态项）
  auto renderPill = [&](const std::string& pid, const std::string& id, const std::wstring& lbl, const std::string& icon,
                        const std::string& badge, const std::string& action_id, const std::string& prompt_tpl,
                        const std::string& dock_kind, bool active, bool disabled) {
    el::ui::Key(fnv1a64("ext_comp_act:" + pid + ":" + id), [&]() {
      el::ui::Row(
          el::Mod().fixedHeight(28.f).background(active ? pal.accent_soft : pal.bg_subtle)
              .border(active ? pal.accent : pal.border_hairline, active ? 1.f : 0.5f).radius(8.f).padding(8.f, 0.f).gapSize(5.f)
              .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
              .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand).opacity(disabled ? 0.5f : 1.f),
          onTap([this, alive = std::weak_ptr<AliveGuard>(alive_guard_), pid, id, action_id, prompt_tpl, dock_kind, lbl, disabled]() {
            if (disabled) return;
            if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
              if (!action_id.empty()) {
                dispatchSlotAction(pid, "composer.actions", action_id,
                                   {{"id", id}, {"sessionId", g->bridge->activeSessionId()}, {"workspace", g->bridge->activeWorkspaceUtf8()}});
              }
              if (!dock_kind.empty()) g->bridge->openDockTab(utf::utf8ToWide(dock_kind), lbl);
              if (!prompt_tpl.empty()) g->bridge->appendComposerDraft(utf::utf8ToWide(prompt_tpl));
            }
          }),
          [&]() {
            if (!icon.empty()) renderPluginSemanticIcon(icon, 13.f, active ? pal.accent : pal.text_secondary);
            emitTxt(lbl, el::Tk::kFontBase, active ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary, 12.f, 500);
            if (!badge.empty()) emitTxt(utf::utf8ToWide(badge), el::Tk::kFontBase, el::Tk::kColorPrimary, 10.5f, 600);
          });
    });
  };
  std::unordered_set<std::string> dyn_ids;
  if (auto cs = mgr_->services().get<plugin::UiContributionStore>()) {
    for (const auto& a : cs->listDynamicActions("composer")) {
      dyn_ids.insert(a.plugin_id + ":" + a.id);
      renderPill(a.plugin_id, a.id, utf::utf8ToWide(en ? a.label_en : a.label_zh), a.icon, a.badge, a.action_id, a.prompt_template, a.dock_tab_kind, a.active, a.disabled);
    }
  }
  if (auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>()) {
    for (const auto& e : reg->list()) {
      for (const auto& a : e.composer_actions) {
        if (!dyn_ids.contains(e.plugin_id + ":" + a.id))
          renderPill(e.plugin_id, a.id, utf::utf8ToWide(en ? a.label_en : a.label_zh), a.icon, {}, a.action_id, a.prompt_template, a.dock_tab_kind, false, false);
      }
    }
  }
}

void UiPluginHost::renderMessageActionsSlot(std::wstring_view message_text, const DshPalette& pal) {
  if (!mgr_) return;
  if (auto ctrl = host_ctrl_.lock(); ctrl && !message_text.empty()) {
    const std::string md_u8 = utf::wideToUtf8(message_text);
    const std::string msg_id = !tls_asst_action_msg_id.empty() ? tls_asst_action_msg_id : ("msg-" + std::to_string(fnv1a64(md_u8)));
    const float delta = tls_asst_action_body_fs - 14.f;
    renderAssistantReadAloudAction(ctrl, pal, bridge_.activeSessionId(), msg_id, md_u8, 28.f + delta, 16.f + delta);
  }
  const bool en = bridge_.isEnglish();
  const std::wstring msg_copy(message_text);
  auto renderPill = [&](const std::string& pid, const std::string& id, const std::wstring& lbl, const std::string& icon,
                        const std::string& action_id, const std::string& prompt_tpl, const std::string& dock_kind, bool disabled) {
    el::ui::Key(fnv1a64("ext_msg_act:" + pid + ":" + id), [&]() {
      el::ui::Row(
          el::Mod().fixedHeight(24.f).background(pal.bg_subtle).border(pal.border_hairline, 0.5f).radius(6.f)
              .padding(7.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center)
              .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand).opacity(disabled ? 0.5f : 1.f),
          onTap([this, alive = std::weak_ptr<AliveGuard>(alive_guard_), pid, id, action_id, prompt_tpl, dock_kind, lbl, msg_copy, disabled]() {
            if (disabled) return;
            if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) {
              if (!action_id.empty()) {
                dispatchSlotAction(pid, "message.actions", action_id,
                                   {{"id", id}, {"sessionId", g->bridge->activeSessionId()}, {"messageText", utf::wideToUtf8(msg_copy)}});
              }
              if (!dock_kind.empty()) g->bridge->openDockTab(utf::utf8ToWide(dock_kind), lbl);
              if (!prompt_tpl.empty()) {
                std::wstring exp = utf::utf8ToWide(prompt_tpl);
                for (size_t pos = 0; (pos = exp.find(L"{{message}}", pos)) != std::wstring::npos; pos += msg_copy.size()) exp.replace(pos, 11, msg_copy);
                g->bridge->appendComposerDraft(exp);
              }
            }
          }),
          [&]() {
            if (!icon.empty()) renderPluginSemanticIcon(icon, 12.f, pal.text_secondary);
            emitTxt(lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f, 500);
          });
    });
  };
  std::unordered_set<std::string> dyn_ids;
  if (auto cs = mgr_->services().get<plugin::UiContributionStore>()) {
    for (const auto& a : cs->listDynamicActions("message")) {
      dyn_ids.insert(a.plugin_id + ":" + a.id);
      renderPill(a.plugin_id, a.id, utf::utf8ToWide(en ? a.label_en : a.label_zh), a.icon, a.action_id, a.prompt_template, a.dock_tab_kind, a.disabled);
    }
  }
  if (auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>()) {
    for (const auto& e : reg->list()) {
      for (const auto& a : e.message_actions) {
        if (!dyn_ids.contains(e.plugin_id + ":" + a.id))
          renderPill(e.plugin_id, a.id, utf::utf8ToWide(en ? a.label_en : a.label_zh), a.icon, a.action_id, a.prompt_template, a.dock_tab_kind, false);
      }
    }
  }
}

void UiPluginHost::renderComposerRightSlot(const DshPalette& pal) {
  if (!mgr_ || !mgr_->isActive("voice-input")) return;
  auto svc = mgr_->services().get<plugin::VoiceInputService>();
  if (!svc) return;

  el::ui::Key(fnv1a64("plugin_composer_right"), [&]() {
    const bool rec = svc->isRecording(), trans = svc->isTranscribing(), en = bridge_.isEnglish();
    auto guard = alive_guard_;
    auto cap_submitted = el::ui::UseState(false);
    auto feedback = el::ui::UseState(VoiceFeedback{});
    auto seen_sid = el::ui::UseState(std::string{});
    auto rec_anchor = el::ui::UseState(VoiceRecordAnchor{});
    const std::string cur_sid = bridge_.activeSessionId();
    if (seen_sid.peek() != cur_sid) {
      seen_sid.mutate() = cur_sid;
      feedback.mutate() = VoiceFeedback{};
    }
    if (!rec && cap_submitted.peek()) cap_submitted.mutate() = false;

    auto startRec = [guard, svc, feedback, rec_anchor, cur_sid, en]() mutable {
      feedback.set(VoiceFeedback{});
      if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
      // 开录瞬间捕获草稿快照与光标偏移，供转写完成后精确插回或保留期间手工编辑
      auto [snap_draft, snap_caret] = guard->bridge->snapshotComposerDraftAndCaret();
      if (auto r = svc->startRecording(); !r) {
        const std::string code = !r.error().code.empty() ? r.error().code : svc->lastErrorCode();
        feedback.set(VoiceFeedback{true, localizeVoiceError(en, code, r.error().message), code});
      } else {
        rec_anchor.set(VoiceRecordAnchor{cur_sid, std::move(snap_draft), snap_caret});
      }
    };

    auto submitTranscribe = [guard, svc, feedback, rec_anchor, cur_sid, en]() mutable {
      // 以点击开始录音时记录的会话 ID、草稿快照与光标偏移为准，防止跨会话串写或覆盖手工编辑
      const VoiceRecordAnchor anchor = rec_anchor.valid() ? rec_anchor.peek() : VoiceRecordAnchor{cur_sid, {}, -1};
      svc->stopAndTranscribeAsync([guard, svc, feedback, en, anchor](Result<std::string> res) mutable {
        std::scoped_lock lk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
        guard->bridge->postUi([guard, svc, feedback, en, anchor, r = std::move(res)]() mutable {
          std::scoped_lock ulk(guard->mu);
          if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
          if (!r) {
            const std::string code = !r.error().code.empty() ? r.error().code : svc->lastErrorCode();
            if (feedback.valid()) feedback.set(VoiceFeedback{true, localizeVoiceError(en, code, r.error().message), code});
            return;
          }
          if (isBlankAscii(r.value())) {
            if (feedback.valid()) feedback.set(VoiceFeedback{true, std::wstring(trW(en, L"未识别到语音", L"No speech recognized")), "empty"});
            return;
          }
          if (feedback.valid()) feedback.set(VoiceFeedback{});
          if (guard->bridge->activeSessionId() == anchor.session_id) {
            guard->bridge->insertVoiceTranscript(utf::utf8ToWide(r.value()), anchor.draft_snapshot, anchor.caret_pos);
          }
        });
      });
    };

    if (rec) {
      if (svc->reachedDurationCap() && !cap_submitted.peek()) {
        cap_submitted.set(true);
        el::postDelayed(0.0, [svc, submitTranscribe]() mutable {
          if (svc && svc->isRecording() && svc->reachedDurationCap()) submitTranscribe();
        });
      }
      el::ui::Key(fnv1a64("plugin_composer_right:rec"), [&]() {
        auto tick = usePaintTick();
        el::ui::Row(el::Mod().fixedHeight(28.f).background(pal.accent_soft).border(pal.accent, 1.f).radius(999.f).padding(10.f, 0.f, 6.f, 0.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
          el::ui::PaintBoxProps bars;
          bars.paint = [svc, tick, bar_col = pal.accent](el::Canvas& cv, const el::Rect& r) {
            const float lvl = std::clamp(svc->currentInputLevel(), 0.f, 1.f);
            const float phase = static_cast<float>(el::animationNowMs() * 0.007);
            for (int i = 0; i < 5; ++i) {
              const float osc = 0.25f + (0.35f + 0.40f * lvl) * std::abs(std::sin(phase + i * 0.85f));
              const float bh = std::max(3.f, (r.h - 3.f) * std::clamp(osc + lvl * 0.35f, 0.2f, 1.f));
              cv.fillRoundRect(el::Rect{r.x + i * 4.5f, r.y + (r.h - bh) * 0.5f, 2.5f, bh}, 1.2f, bar_col);
            }
            if (svc->isRecording()) schedulePaintTick(tick, r, 2.f, 1.0 / 24.0);
          };
          el::ui::PaintBox(bars, el::Mod().fixedWidth(22.f).fixedHeight(16.f));
          emitCircleBtn(20.f, el::Color(0u), onTap([svc]() { svc->cancelRecording(); }),
                        [&]() { renderDshIcon(DshIcon::WinClose, 11.f, pal.text_secondary); });
          emitCircleBtn(20.f, pal.accent, onTap(submitTranscribe),
                        [&]() { renderDshIcon(DshIcon::StopSquare, 11.f, el::Color(0xFFFFFFFFu)); });
        });
      });
      return;
    }

    static constexpr std::string_view kMicSvg =
        R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3Z"/><path d="M19 10v2a7 7 0 0 1-14 0v-2"/><line x1="12" x2="12" y1="19" y2="22"/></svg>)";

    const VoiceFeedback fb = feedback.get();
    if (!trans && fb.visible) {
      el::ui::Key(fnv1a64("plugin_composer_right:fb"), [&]() {
        auto ctrl = host_ctrl_.lock();
        el::ui::Row(el::Mod().fixedHeight(28.f).background(pal.hover_danger).border(pal.danger.withAlpha(0.45f), 0.5f)
                        .radius(999.f).padding(8.f, 0.f, 6.f, 0.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
          emitCircleBtn(18.f, el::Color(0u), onTap([feedback]() mutable { feedback.set(VoiceFeedback{}); }),
                        [&]() { renderDshIcon(DshIcon::WinClose, 10.f, pal.text_secondary); });
          renderDshTooltip(fb.text, el::Placement::AboveCenter, [&]() {
            emitTxt(fb.text, el::Tk::kFontBase, el::Tk::kColorDanger, 11.5f, 500, false, 1, el::Mod().maxSize(180.f, 20.f));
          }, {}, 250);
          if (ctrl && (fb.code == "sign-in-required" || fb.code == "api-key-invalid" || fb.code == "no-asr-endpoint")) {
            el::ui::Box(el::Mod().fixedHeight(20.f).padding(6.f, 0.f).background(pal.bg_elevated).border(pal.border_card, 0.5f)
                            .radius(999.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                        onTap([ctrl, feedback, code = fb.code]() mutable {
                          feedback.set(VoiceFeedback{});
                          if (code == "sign-in-required") ctrl->openAccountSignInModal(true);
                          else if (code == "api-key-invalid") ctrl->openSettings(SettingsSection::Models);
                          else ctrl->openPluginsPage("voice-input");
                        }), [&]() { emitTxt(fb.code == "sign-in-required" ? trW(en, L"登录", L"Sign in") : trW(en, L"设置", L"Settings"), el::Tk::kFontBase, el::Tk::kColorPrimary, 11.f, 500); });
          }
          renderDshTooltip(trW(en, L"重新录音", L"Record again"), el::Placement::AboveCenter, [&]() {
            emitCircleBtn(22.f, pal.bg_elevated, onTap(startRec),
                          [&]() { paintInlineSvg("plugin_voice_mic", kMicSvg, 13.f, pal.accent); });
          }, {}, 250);
        });
      });
      return;
    }

    el::ui::Key(fnv1a64("plugin_composer_right:idle"), [&]() {
      renderDshTooltip(trW(en, L"语音输入", L"Voice input"), el::Placement::AboveCenter, [&]() {
        el::ui::Row(
            el::Mod().fixedHeight(28.f).minSize(28.f, 28.f).background(pal.bg_hover).radius(999.f).padding(trans ? 10.f : 6.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(trans ? el::CursorShape::Arrow : el::CursorShape::Hand),
            onTap([startRec, trans]() mutable { if (!trans) startRec(); }), [&]() {
              paintInlineSvg("plugin_voice_mic", kMicSvg, 15.f, trans ? pal.accent : pal.text_secondary);
              if (trans) emitTxt(trW(en, L"转写中…", L"Transcribing…"), el::Tk::kFontBase, el::Tk::kColorPrimary, 11.5f);
            });
      });
    });
  });
}

void UiPluginHost::openChatImportModal() {
  if (!import_modal_) return;
  auto c = host_ctrl_.lock();
  openChatImportModalState(import_modal_, utf::utf8ToWide(bridge_.activeWorkspaceUtf8()), c && c->accountSnapshot().signed_in);
  bridge_.requestRecompose();
}

void UiPluginHost::closeChatImportModal() { closeChatImportModalState(import_modal_); bridge_.requestRecompose(); }
bool UiPluginHost::isChatImportModalOpen() const noexcept { return isChatImportModalStateOpen(import_modal_); }
void UiPluginHost::renderChatImportModal(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  renderChatImportModalDialog(import_modal_, ctrl, pal);
}

}  // namespace dsh::ui
