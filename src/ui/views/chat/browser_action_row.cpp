#include "ui/views/chat/browser_action_row.h"

#include "base/utf.h"
#include "net/url.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/tool_card_blocks.h"
#include "ui/widgets/view_common.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

std::string excerptOneLine(std::string_view text, size_t max_chars = 96) {
  size_t nl = text.find('\n');
  if (nl != std::string_view::npos && nl > 0 && text[nl - 1] == '\r') --nl;
  const std::string_view line = (nl == std::string_view::npos) ? text : text.substr(0, nl);
  std::wstring w = utf::utf8ToWide(line);
  const bool cut = w.size() > max_chars;
  if (cut) w.resize(max_chars);
  std::string out = utf::wideToUtf8(w);
  if (cut || nl != std::string_view::npos) out += "…";
  return out;
}

std::wstring formatPrettyArgsJson(const std::string& raw) {
  if (raw.empty()) return {};
  auto parsed = nlohmann::json::parse(raw, nullptr, false);
  if (!parsed.is_discarded()) {
    return utf::utf8ToWide(parsed.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
  }
  return utf::utf8ToWide(raw);
}

std::wstring firstLineTextW(std::wstring_view s) {
  const size_t pos = s.find_first_of(L"\r\n");
  std::wstring line = (pos == std::wstring_view::npos) ? std::wstring(s) : std::wstring(s.substr(0, pos));
  if (line.size() > 140) line = line.substr(0, 140) + L"…";
  return line;
}

struct BrowserActionDisplay {
  DshIcon icon = DshIcon::GlobeBrowser;
  std::wstring title;
  std::wstring summary;
  bool is_screenshot = false;
};

BrowserActionDisplay buildBrowserActionDisplay(std::wstring_view tool_name,
                                              const std::string& args_utf8,
                                              bool en,
                                              const TrFn& tr) {
  BrowserActionDisplay out;
  nlohmann::json a = nlohmann::json::object();
  if (!args_utf8.empty()) {
    auto parsed = nlohmann::json::parse(args_utf8, nullptr, false);
    if (parsed.is_object()) a = std::move(parsed);
  }

  auto hostOrUrl = [](const std::string& url) -> std::string {
    if (url.empty()) return {};
    if (auto p = net::parseHttpUrl(url); p && !p->host.empty()) {
      const std::string tail = (p->path_and_query.size() > 1) ? p->path_and_query : std::string{};
      return excerptOneLine(p->host + tail, 72);
    }
    return excerptOneLine(url, 72);
  };

  if (tool_name == L"browser_navigate") {
    out.icon = DshIcon::GlobeBrowser;
    out.title = trText(tr, en, L"打开网页", L"Open page");
    out.summary = utf::utf8ToWide(hostOrUrl(safeJsonStr(a, "url")));
  } else if (tool_name == L"browser_set_viewport") {
    out.icon = DshIcon::Monitor;
    out.title = trText(tr, en, L"切换视口", L"Set viewport");
    std::string vp = safeJsonStr(a, "preset");
    if (vp.empty() && a.contains("viewport") && a["viewport"].is_string()) {
      vp = a["viewport"].get<std::string>();
    }
    if (vp.empty()) {
      const int64_t w = safeJsonInt(a, "width", 0);
      const int64_t h = safeJsonInt(a, "height", 0);
      if (w > 0 && h > 0) vp = std::to_string(w) + "×" + std::to_string(h);
    }
    out.summary = utf::utf8ToWide(vp);
  } else if (tool_name == L"browser_snapshot") {
    out.icon = DshIcon::Eye;
    out.title = trText(tr, en, L"读取页面结构", L"Read page");
  } else if (tool_name == L"browser_click") {
    out.icon = DshIcon::CursorPointer;
    const bool dbl = safeJsonBool(a, "double_click", false);
    const std::string btn = safeJsonStr(a, "button", "left");
    if (btn == "right") out.title = trText(tr, en, L"右键点击", L"Right-click");
    else if (dbl) out.title = trText(tr, en, L"双击元素", L"Double-click");
    else out.title = trText(tr, en, L"点击元素", L"Click element");
    std::string target = safeJsonStr(a, "ref", safeJsonStr(a, "uid"));
    if (target.empty()) target = safeJsonStr(a, "selector");
    out.summary = utf::utf8ToWide(excerptOneLine(target, 64));
  } else if (tool_name == L"browser_type") {
    out.icon = DshIcon::KeyboardOutline;
    out.title = trText(tr, en, L"输入文本", L"Type text");
    const std::string txt = safeJsonStr(a, "text", safeJsonStr(a, "value"));
    const std::string ref = safeJsonStr(a, "ref", safeJsonStr(a, "selector"));
    std::string s;
    if (!txt.empty()) s = "\"" + excerptOneLine(txt, 56) + "\"";
    if (!ref.empty()) s = s.empty() ? ref : (ref + " · " + s);
    out.summary = utf::utf8ToWide(s);
  } else if (tool_name == L"browser_press_key") {
    out.icon = DshIcon::KeyboardOutline;
    out.title = trText(tr, en, L"按键", L"Press key");
    out.summary = utf::utf8ToWide(excerptOneLine(safeJsonStr(a, "key"), 40));
  } else if (tool_name == L"browser_scroll") {
    out.icon = DshIcon::ChevronsUpDown;
    out.title = trText(tr, en, L"滚动页面", L"Scroll page");
    const std::string dir = safeJsonStr(a, "direction", "down");
    const int64_t px = safeJsonInt(a, "amount", 600);
    out.summary = utf::utf8ToWide(dir + " · " + std::to_string(px) + "px");
  } else if (tool_name == L"browser_screenshot") {
    out.icon = DshIcon::ScreenshotOutline;
    out.title = trText(tr, en, L"截取网页", L"Capture page");
    out.is_screenshot = true;
    if (safeJsonBool(a, "full_page", false)) out.summary = trText(tr, en, L"整页", L"Full page");
  } else if (tool_name == L"browser_wait") {
    out.icon = DshIcon::CalendarClock;
    out.title = trText(tr, en, L"等待页面", L"Wait for page");
    std::string target = safeJsonStr(a, "text", safeJsonStr(a, "selector"));
    if (target.empty() && a.contains("ms")) {
      target = std::to_string(safeJsonInt(a, "ms", 1000)) + "ms";
    }
    out.summary = utf::utf8ToWide(excerptOneLine(target, 64));
  } else if (tool_name == L"browser_eval") {
    out.icon = DshIcon::CodeBrackets;
    out.title = trText(tr, en, L"执行页面脚本", L"Run script");
    out.summary = utf::utf8ToWide(excerptOneLine(safeJsonStr(a, "expression"), 72));
  } else if (tool_name == L"browser_tabs") {
    out.icon = DshIcon::LayersStack;
    out.title = trText(tr, en, L"管理浏览器页签", L"Browser tabs");
    const std::string act = safeJsonStr(a, "action", "list");
    const std::string url = hostOrUrl(safeJsonStr(a, "url"));
    out.summary = utf::utf8ToWide(url.empty() ? act : (act + " · " + url));
  } else {
    out.icon = DshIcon::GlobeBrowser;
    out.title = std::wstring(tool_name);
  }
  return out;
}

// 在截屏缩略图上叠加钴蓝点击准星与双圈微光（坐标按图像原始宽高比等比缩放居中对齐 ImageFit::Contain）
void renderScreenshotClickReticle(double marker_nx, double marker_ny, int img_w, int img_h) {
  if (marker_nx < 0.0 || marker_nx > 1.0 || marker_ny < 0.0 || marker_ny > 1.0) return;
  el::ui::PaintBoxProps pb;
  pb.measure = [](const el::Constraints& c) -> el::Size {
    return {c.availableWidth(), c.availableHeight()};
  };
  pb.paint = [marker_nx, marker_ny, img_w, img_h](el::Canvas& cv, const el::Rect& r) {
    if (r.w < 24.f || r.h < 24.f) return;
    el::Rect fit = r;
    if (img_w > 0 && img_h > 0) {
      const float aspect = static_cast<float>(img_w) / static_cast<float>(img_h);
      const float box_aspect = r.w / r.h;
      if (box_aspect > aspect) {
        const float w = r.h * aspect;
        fit = {r.x + (r.w - w) * 0.5f, r.y, w, r.h};
      } else {
        const float h = r.w / aspect;
        fit = {r.x, r.y + (r.h - h) * 0.5f, r.w, h};
      }
    }
    const float cx = fit.x + static_cast<float>(marker_nx) * fit.w;
    const float cy = fit.y + static_cast<float>(marker_ny) * fit.h;
    const el::Color cobalt = el::Color::rgb(0x4082EDu);
    const el::Color halo = el::Color::rgb(0x6BA9FAu);
    cv.fillEllipse({cx - 14.f, cy - 14.f, 28.f, 28.f}, halo.withAlpha(0.22f));
    cv.strokeRoundRect({cx - 10.f, cy - 10.f, 20.f, 20.f}, 10.f, halo.withAlpha(0.88f), 1.8f);
    cv.fillEllipse({cx - 3.5f, cy - 3.5f, 7.f, 7.f}, cobalt);
    cv.strokeRoundRect({cx - 3.5f, cy - 3.5f, 7.f, 7.f}, 3.5f, el::Color::rgb(0xFFFFFFu).withAlpha(0.95f), 1.2f);
  };
  el::ui::PaintBox(pb, el::Mod().fillMaxSize());
}

}  // namespace

bool isBrowserActionToolName(std::wstring_view tool_name) noexcept {
  return tool_name == L"browser_navigate" || tool_name == L"browser_set_viewport" ||
         tool_name == L"browser_snapshot" || tool_name == L"browser_click" ||
         tool_name == L"browser_type" || tool_name == L"browser_press_key" ||
         tool_name == L"browser_scroll" || tool_name == L"browser_screenshot" ||
         tool_name == L"browser_wait" || tool_name == L"browser_eval" ||
         tool_name == L"browser_tabs";
}

void renderBrowserActionItem(const std::shared_ptr<AppController>& ctrl,
                             const ChatDisplayItem& item,
                             const DshPalette& pal,
                             float body_fs,
                             float secondary_fs,
                             std::function<void()> on_toggle_collapse) {
  const bool en = ctrl->isEnglish();
  const TrFn tr = [&ctrl](const wchar_t* zh, const wchar_t* en_s) { return std::wstring(ctrl->tr(zh, en_s)); };
  const std::string lang = ctrl->config().language;
  const float delta = body_fs - 14.f;
  const float row_lh = 24.f + delta;
  auto scope_hover = el::ui::UseState(false);
  auto row_hover = el::ui::UseState(false);
  auto img_preview_urls = el::ui::UseState(std::vector<std::wstring>{});

  struct BrowserRowCache {
    bool initialized = false;
    bool en = false;
    std::string lang;
    std::wstring tool_name;
    std::string args_utf8;
    BrowserActionDisplay disp;
    std::wstring pretty_args_w;
    bool args_formatted = false;
  };
  auto row_cache = el::ui::UseState(std::make_shared<BrowserRowCache>());
  auto cache_ptr = row_cache.peek();
  if (!cache_ptr->initialized || cache_ptr->en != en || cache_ptr->lang != lang ||
      cache_ptr->tool_name != item.tool_name || cache_ptr->args_utf8 != item.tool_args_utf8) {
    cache_ptr->initialized = true;
    cache_ptr->en = en;
    cache_ptr->lang = lang;
    cache_ptr->tool_name = item.tool_name;
    cache_ptr->args_utf8 = item.tool_args_utf8;
    cache_ptr->disp = buildBrowserActionDisplay(item.tool_name, item.tool_args_utf8, en, tr);
    cache_ptr->pretty_args_w.clear();
    cache_ptr->args_formatted = false;
  }
  const BrowserActionDisplay& disp = cache_ptr->disp;

  const bool hot = row_hover.get();
  const bool is_open = !item.collapsed;
  const bool running = !item.tool_done && !item.interrupted && ctrl->isAgentRunning();
  const bool preparing = running && item.tool_args_utf8.empty() && item.tool_output_utf8.empty();
  const bool has_inspect = ctrl->config().show_code_work_view && !item.call_id.empty();
  const bool has_body = !item.tool_args_utf8.empty() || !item.tool_output_utf8.empty() ||
                        !item.image_attachment_id.empty();
  const bool expandable = !preparing && (has_body || has_inspect);
  const bool open = is_open && expandable;

  std::wstring summary = disp.summary;
  el::TokenId summary_tok = (hot && expandable) ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
  if (item.interrupted) {
    summary = trText(tr, en, L"已停止", L"Stopped");
    summary_tok = warnLabelToken();
  } else if (item.is_error) {
    const std::wstring reason = !item.tool_error_summary.empty()
                                    ? item.tool_error_summary
                                    : firstLineTextW(utf::utf8ToWide(item.tool_output_utf8));
    summary = reason.empty() ? trText(tr, en, L"失败", L"Failed")
                             : trTextSub(tr, en, L"失败：{message}", L"Failed: {message}",
                                         L"{message}", reason);
    summary_tok = el::Tk::kColorDanger;
  }

  const el::Color fg = (hot && expandable) ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId title_tok = (hot && expandable) ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;

  el::ui::Column(
      el::Mod().fillMaxWidth(),
      [scope_hover](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) scope_hover.set(true);
        else if (ev.type == el::EventType::PointerLeave) scope_hover.set(false);
        return false;
      },
      [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(row_lh)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(expandable ? el::CursorShape::Hand : el::CursorShape::Arrow),
            makeHoverClickHandler(row_hover, expandable, [ctrl, id = item.stable_id, cb = std::move(on_toggle_collapse)]() {
              if (cb) cb();
              else ctrl->toggleItemCollapsed(id);
            }),
            [&]() {
              const float ic_sz = 14.f + delta;
              renderCrossFadeSlotChevron(
                  expandable && (hot || open), open, ic_sz,
                  [ic = disp.icon, ic_sz, fg]() { renderDshIcon(ic, ic_sz, fg); },
                  fg, false);

              if (running || preparing) {
                const std::wstring live_row = summary.empty() ? disp.title : (disp.title + L" · " + summary);
                el::ui::TextShimmerProps sh;
                sh.text = live_row;
                sh.active = true;
                sh.fontSize = secondary_fs;
                sh.weight = 400;
                sh.baseColor = fg;
                sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
                el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
              } else {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = secondary_fs;
                tf.weight = 400;
                tf.lineHeight = row_lh;
                const float title_w = std::ceil(el::measureText(disp.title, tf, 1000.f, false).w) + 1.f;
                el::ui::TextProps tp{disp.title, el::Tk::kFontBase, title_tok};
                tp.fontSpec = &tf;
                tp.wrap = false;
                el::ui::Text(tp, el::Mod().fixedWidth(title_w));

                if (!summary.empty()) {
                  el::ui::Box(el::Mod().fixedWidth(3.f).fixedHeight(3.f).radius(1.5f).background(pal.text_muted.withAlpha(0.65f)));
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = secondary_fs;
                  sf.weight = 400;
                  sf.lineHeight = row_lh;
                  el::ui::TextProps sp{summary, el::Tk::kFontBase, summary_tok};
                  sp.fontSpec = &sf;
                  sp.maxLines = 1;
                  sp.ellipsis = true;
                  el::ui::Text(sp, el::Mod().growWeight(1.f));
                }
              }
            });

        if (open) {
          std::wstring screenshot_path;
          double marker_nx = -1.0;
          double marker_ny = -1.0;
          int img_w = 0;
          int img_h = 0;
          const bool is_shot = disp.is_screenshot || item.tool_card_type == "browser_screenshot";
          if (!item.is_error && !item.interrupted && is_shot) {
            const nlohmann::json mj = item.hasToolMeta() ? item.parseToolMeta() : nlohmann::json{};
            // 纯文本模型不注入多模态 Image 块时，回退读取 meta.attachmentId 仍可在聊天流展开缩略图与点击准星
            const std::string att_id =
                !item.image_attachment_id.empty() ? item.image_attachment_id : safeJsonStr(mj, "attachmentId");
            if (!att_id.empty()) {
              screenshot_path = ctrl->resolveAttachmentImagePath(att_id);
              marker_nx = safeJsonDouble(mj, "marker_nx", -1.0);
              marker_ny = safeJsonDouble(mj, "marker_ny", -1.0);
              img_w = static_cast<int>(safeJsonInt(mj, "width", 0));
              img_h = static_cast<int>(safeJsonInt(mj, "height", 0));
            }
          }

          el::ui::Box(el::Mod().fillMaxWidth().padding(20.f, 4.f, 0.f, 4.f), [&]() {
            el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
              if (!screenshot_path.empty()) {
                el::ui::Key(0x425253484F54ULL, [&]() {
                  // 按图像真实宽高比锁定容器与 Image 尺寸（elcpp Leaf 不响应 fillMaxSize），保证移动端/极小图与缺图态边界像素级重合
                  el::Modifier stack_mod = el::Mod().radius(12.f).clipContent();
                  el::Modifier img_mod = el::Mod().radius(12.f).border(pal.border_l1, 1.f).cursorShape(el::CursorShape::Hand);
                  if (img_w > 0 && img_h > 0) {
                    const float sc = std::min({1.f, 480.f / static_cast<float>(img_w), 280.f / static_cast<float>(img_h)});
                    const float bw = std::max(24.f, std::round(static_cast<float>(img_w) * sc));
                    const float bh = std::max(24.f, std::round(static_cast<float>(img_h) * sc));
                    stack_mod.fixedWidth(bw).fixedHeight(bh);
                    img_mod.fixedWidth(bw).fixedHeight(bh);
                  } else {
                    stack_mod.maxSize(480.f, 280.f);
                    img_mod.maxSize(480.f, 280.f);
                  }
                  el::ui::Stack(std::move(stack_mod), [&]() {
                    std::vector<std::wstring> urls = {screenshot_path};
                    if (img_preview_urls.peek() != urls) img_preview_urls.mutate() = urls;
                    el::ui::ImageProps ip;
                    ip.src = screenshot_path;
                    ip.fit = el::ui::ImageFit::Contain;
                    ip.previewList = &img_preview_urls.peek();
                    ip.initialIndex = 0;
                    ip.hideOnClickModal = true;
                    el::ui::Image(ip, std::move(img_mod));
                    if (marker_nx >= 0.0 && marker_ny >= 0.0) {
                      renderScreenshotClickReticle(marker_nx, marker_ny, img_w, img_h);
                    }
                  });
                });
              } else {
                if (!cache_ptr->args_formatted) {
                  cache_ptr->pretty_args_w = formatPrettyArgsJson(item.tool_args_utf8);
                  cache_ptr->args_formatted = true;
                }
                const std::wstring out_w = utf::utf8ToWide(item.tool_output_utf8);
                renderIoCardBlock(ctrl, cache_ptr->pretty_args_w, out_w, item.is_error,
                                  item.tool_done && !item.interrupted, pal);
              }

              if (has_inspect && scope_hover.get()) {
                el::EmitSpec overlay;
                overlay.kind = el::ComponentKind::Box;
                overlay.layout = el::LayoutKind::Row;
                overlay.hitTestable = false;
                el::Emit(overlay,
                         el::Mod().fillMaxWidth().padding(0.f, 12.f, 12.f, 0.f)
                             .justifyContent(el::Justify::End).alignItems(el::Align::Start),
                         [&]() {
                           renderInspectPill(ctrl, pal, [ctrl, cid = item.call_id, seq = item.seq]() {
                             ctrl->inspectToolCallInTrajectory(cid, seq);
                           });
                         });
              }
            });
          });
        }
      });
}

}  // namespace dsh::ui
