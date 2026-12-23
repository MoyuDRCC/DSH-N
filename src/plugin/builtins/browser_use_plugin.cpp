#include "plugin/builtins/builtin_registrars.h"

#include "base/utf.h"
#include "compat/attachments.h"
#include "llm/types.h"
#include "net/url.h"
#include "plugin/services/browser_service.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "plugin/builtins/browser_use_plugin_internal.h"

namespace dsh::plugin::browser_use_plugin_detail {

agent::ToolResult execNavigate(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  const auto cfg = st.config();
  auto valid_url = validateBrowserUrl(llm::jsonStrOr(args, "url"), cfg);
  if (!valid_url) return {valid_url.error().code + ": " + valid_url.error().message, true};
  const std::string req_tab = llm::jsonStrOr(args, "tab_id");
  auto parsed_vp = parseViewportParam(args, false);
  if (!parsed_vp) return {parsed_vp.error().code + ": " + parsed_vp.error().message, true};
  const std::optional<BrowserViewportSpec> def_vp =
      cfg.default_viewport.active() ? std::optional<BrowserViewportSpec>(cfg.default_viewport) : std::nullopt;
  st.clearClickMarker(ctx.session_id);
  {
    BrowserVisualCue pre_cue;
    pre_cue.action = BrowserVisualAction::Navigate;
    pre_cue.label = shortHostLabel(*valid_url);
    emitVisualCue(**bridge, cfg, ctx, req_tab, pre_cue);
  }
  auto res = (*bridge)->navigate(ctx.session_id, req_tab, *valid_url,
                                 cfg.auto_open_dock, cfg.timeout_ms, ctx.stop, *parsed_vp, def_vp);
  if (!res) return {res.error().code + ": " + res.error().message, true};
  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Navigate;
    cue.label = shortHostLabel(res->url.empty() ? *valid_url : res->url);
    emitVisualCue(**bridge, cfg, ctx, res->tab_id, cue);
  }
  // 重定向落地后二次校验最终 URL，防止通过 302 绕过域名白名单或云元数据限制
  if (auto policy = validatePageUrlPolicy(res->url, cfg); !policy) {
    return {policy.error().code + ": Redirected to blocked URL (" + res->url + "): " + policy.error().message, true};
  }
  nlohmann::json out = {
      {"tab_id", res->tab_id}, {"url", res->url}, {"title", res->title}, {"viewport", viewportToJson(res->viewport)}};
  return {out.dump(2), false, out};
}

agent::ToolResult execSetViewport(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  auto parsed_vp = parseViewportParam(args, true);
  if (!parsed_vp || !parsed_vp->has_value()) {
    return {parsed_vp ? "BROWSER_INVALID_VIEWPORT: Missing viewport specification"
                      : (parsed_vp.error().code + ": " + parsed_vp.error().message),
            true};
  }
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  const bool reload_on_change = llm::jsonBoolOr(args, "reload", true);
  st.clearClickMarker(ctx.session_id);
  auto res = (*bridge)->setViewport(ctx.session_id, tab_id, **parsed_vp, reload_on_change, ctx.stop);
  if (!res) return {res.error().code + ": " + res.error().message, true};
  nlohmann::json out = {
      {"tab_id", res->tab_id}, {"url", res->url}, {"viewport", viewportToJson(res->viewport)}};
  return {out.dump(2), false, out};
}

agent::ToolResult execSnapshot(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Observe)) return *gate;
  const auto cfg = st.config();
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Snapshot;
    emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
  }
  const int max_chars = std::clamp<int>(static_cast<int>(llm::jsonIntOr(args, "max_chars", 16000)), 1000, 48000);
  std::string script(kSnapshotScriptTemplate);
  if (const size_t p = script.find("__MAX_CHARS__"); p != std::string::npos) {
    script.replace(p, 13, std::to_string(max_chars));
  }
  auto res = (*bridge)->evalJs(ctx.session_id, tab_id, script, cfg.timeout_ms, ctx.stop);
  if (!res) return {res.error().code + ": " + res.error().message, true};
  const auto payload = parseJsEvalPayload(*res);
  if (!payload.is_object()) return {"BROWSER_SNAPSHOT_ERROR: Unable to read page DOM snapshot", true};

  const std::string page_url = llm::jsonStrOr(payload, "url");
  if (auto policy = validatePageUrlPolicy(page_url, cfg); !policy) {
    return {policy.error().code + ": Current page URL blocked: " + policy.error().message, true};
  }

  std::ostringstream ss;
  ss << kUntrustedNotice << "\n\n"
     << "URL: " << page_url << "\n"
     << "Title: " << llm::jsonStrOr(payload, "title") << "\n";
  if (payload.contains("viewport") && payload["viewport"].is_object() &&
      payload.contains("scroll") && payload["scroll"].is_object()) {
    ss << "Viewport: " << llm::jsonIntOr(payload["viewport"], "width", 0) << "x"
       << llm::jsonIntOr(payload["viewport"], "height", 0)
       << " | ScrollY: " << llm::jsonIntOr(payload["scroll"], "y", 0) << "/"
       << llm::jsonIntOr(payload["scroll"], "maxY", 0)
       << " | Refs: " << llm::jsonIntOr(payload, "refCount", 0) << "\n\n";
  }
  ss << llm::jsonStrOr(payload, "text");
  if (llm::jsonBoolOr(payload, "truncated", false)) ss << "\n\n(Snapshot truncated. Scroll or increase max_chars.)";
  return {ss.str(), false};
}

agent::ToolResult execClick(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  const auto cfg = st.config();
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  const std::string ref = llm::jsonStrOr(args, "ref", llm::jsonStrOr(args, "uid"));
  const std::string sel = llm::jsonStrOr(args, "selector");
  if (ref.empty() && sel.empty()) return {"BROWSER_INVALID_ARGS: browser_click requires 'ref' or 'selector'", true};
  auto loc_res = (*bridge)->evalJs(ctx.session_id, tab_id, buildLocateElementScript(ref, sel, false), cfg.timeout_ms, ctx.stop);
  if (!loc_res) return {loc_res.error().code + ": " + loc_res.error().message, true};
  const auto loc = parseJsEvalPayload(*loc_res);
  if (!loc.is_object() || !llm::jsonBoolOr(loc, "ok", false)) {
    return {"BROWSER_ELEMENT_NOT_FOUND: " + llm::jsonStrOr(loc, "error", "Element not located"), true};
  }
  const double x = readJsonDouble(loc, "x"), y = readJsonDouble(loc, "y");
  const double vw = readJsonDouble(loc, "vw"), vh = readJsonDouble(loc, "vh");
  const std::string btn = llm::jsonStrOr(args, "button", "left");
  const bool dbl = llm::jsonBoolOr(args, "double_click", false);
  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Click;
    cue.has_point = true;
    cue.x = x;
    cue.y = y;
    const double rw = readJsonDouble(loc, "rw"), rh = readJsonDouble(loc, "rh");
    cue.has_rect = (rw > 0.5 && rh > 0.5);
    cue.rect_x = readJsonDouble(loc, "rx");
    cue.rect_y = readJsonDouble(loc, "ry");
    cue.rect_w = rw;
    cue.rect_h = rh;
    cue.click_count = dbl ? 2 : 1;
    cue.button = btn;
    cue.label = llm::jsonStrOr(loc, "label", ref.empty() ? sel : ref);
    cue.wait_for_flight = true;
    emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
  }
  // 虚拟指针飞行结束后复核人机门控，防止飞行期间用户点击暂停/接管/急停仍误派发真实点击
  if (auto post_gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *post_gate;
  auto r = dispatchCdpMouseClick(**bridge, ctx.session_id, tab_id, x, y, btn, dbl, cfg.timeout_ms, ctx.stop);
  if (!r) return {r.error().code + ": " + r.error().message, true};
  st.recordClickMarker(ctx.session_id, tab_id, "click", x, y, vw, vh);
  return {"Clicked " + (ref.empty() ? sel : ref) + " at (" + std::to_string(static_cast<int>(x)) + ", " +
              std::to_string(static_cast<int>(y)) + ").", false};
}

agent::ToolResult execType(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  const auto cfg = st.config();
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  const std::string ref = llm::jsonStrOr(args, "ref", llm::jsonStrOr(args, "uid"));
  const std::string sel = llm::jsonStrOr(args, "selector");
  const std::string text = llm::jsonStrOr(args, "text", llm::jsonStrOr(args, "value"));
  if (!ref.empty() || !sel.empty()) {
    auto loc_res = (*bridge)->evalJs(ctx.session_id, tab_id, buildLocateElementScript(ref, sel, true), cfg.timeout_ms, ctx.stop);
    if (!loc_res) return {loc_res.error().code + ": " + loc_res.error().message, true};
    const auto loc = parseJsEvalPayload(*loc_res);
    if (!loc.is_object() || !llm::jsonBoolOr(loc, "ok", false)) {
      return {"BROWSER_ELEMENT_NOT_FOUND: " + llm::jsonStrOr(loc, "error", "Element not located"), true};
    }
    const double x = readJsonDouble(loc, "x"), y = readJsonDouble(loc, "y");
    const double vw = readJsonDouble(loc, "vw"), vh = readJsonDouble(loc, "vh");
    {
      BrowserVisualCue cue;
      cue.action = BrowserVisualAction::Type;
      cue.has_point = true;
      cue.x = x;
      cue.y = y;
      const double rw = readJsonDouble(loc, "rw"), rh = readJsonDouble(loc, "rh");
      cue.has_rect = (rw > 0.5 && rh > 0.5);
      cue.rect_x = readJsonDouble(loc, "rx");
      cue.rect_y = readJsonDouble(loc, "ry");
      cue.rect_w = rw;
      cue.rect_h = rh;
      cue.label = llm::jsonStrOr(loc, "label", ref.empty() ? sel : ref);
      cue.wait_for_flight = true;
      emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
    }
    if (auto post_gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *post_gate;
    if (auto clk = dispatchCdpMouseClick(**bridge, ctx.session_id, tab_id, x, y,
                                         "left", false, cfg.timeout_ms, ctx.stop); !clk) {
      return {clk.error().code + ": " + clk.error().message, true};
    }
    st.recordClickMarker(ctx.session_id, tab_id, "type", x, y, vw, vh);
  } else {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Type;
    emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
  }
  if (llm::jsonBoolOr(args, "clear", true)) {
    // 先在聚焦控件内全选内容（兼容隐藏/离屏态无 OS 键盘焦点的 WebView2），再用真实 CDP Backspace 删除触发框架 input 事件
    (void)(*bridge)->evalJs(ctx.session_id, tab_id,
        "(()=>{const a=document.activeElement;if(!a)return false;if(typeof a.select==='function'){a.select();return true;}"
        "if(a.isContentEditable){const r=document.createRange();r.selectNodeContents(a);const s=window.getSelection();s.removeAllRanges();s.addRange(r);return true;}return false;})()",
        3'000, ctx.stop);
    if (auto bs = dispatchCdpKeyChord(**bridge, ctx.session_id, tab_id, "Backspace", cfg.timeout_ms, ctx.stop); !bs) return {bs.error().code + ": " + bs.error().message, true};
  }
  if (!text.empty()) {
    if (auto ins = (*bridge)->callCdp(ctx.session_id, tab_id, "Input.insertText", nlohmann::json{{"text", text}}.dump(), cfg.timeout_ms, ctx.stop); !ins) return {ins.error().code + ": " + ins.error().message, true};
  }
  const bool submit = llm::jsonBoolOr(args, "submit", false);
  if (submit) {
    BrowserVisualCue enter_cue;
    enter_cue.action = BrowserVisualAction::PressKey;
    enter_cue.label = "Enter";
    emitVisualCue(**bridge, cfg, ctx, tab_id, enter_cue);
    if (auto ent = dispatchCdpKeyChord(**bridge, ctx.session_id, tab_id, "Enter", cfg.timeout_ms, ctx.stop); !ent) return {ent.error().code + ": " + ent.error().message, true};
  }
  return {"Typed " + std::to_string(text.size()) + " byte(s)" + (submit ? " and submitted." : "."), false};
}

agent::ToolResult execPressKey(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  const auto cfg = st.config();
  const std::string key = llm::jsonStrOr(args, "key");
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::PressKey;
    cue.label = key;
    emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
  }
  auto r = dispatchCdpKeyChord(**bridge, ctx.session_id, tab_id, key, cfg.timeout_ms, ctx.stop);
  if (!r) return {r.error().code + ": " + r.error().message, true};
  return {"Pressed key: " + key, false};
}

agent::ToolResult execScroll(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  st.clearClickMarker(ctx.session_id);
  const auto cfg = st.config();
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  const std::string dir = toLowerAscii(llm::jsonStrOr(args, "direction", "down"));
  if (dir != "down" && dir != "up" && dir != "left" && dir != "right") {
    return {"BROWSER_INVALID_ARGS: direction must be one of down, up, left, right", true};
  }
  const int amount = std::clamp<int>(static_cast<int>(llm::jsonIntOr(args, "amount", 600)), 50, 5000);
  const double dx = (dir == "right") ? amount : ((dir == "left") ? -amount : 0.0);
  const double dy = (dir == "down") ? amount : ((dir == "up") ? -amount : 0.0);

  double x = 200.0, y = 200.0;
  const std::string ref = llm::jsonStrOr(args, "ref"), sel = llm::jsonStrOr(args, "selector");
  if (!ref.empty() || !sel.empty()) {
    if (auto loc_res = (*bridge)->evalJs(ctx.session_id, tab_id, buildLocateElementScript(ref, sel, false), cfg.timeout_ms, ctx.stop)) {
      const auto loc = parseJsEvalPayload(*loc_res);
      if (loc.is_object() && llm::jsonBoolOr(loc, "ok", false)) {
        x = readJsonDouble(loc, "x", x);
        y = readJsonDouble(loc, "y", y);
      }
    }
  } else if (auto vp = (*bridge)->evalJs(
                 ctx.session_id, tab_id,
                 "JSON.stringify({x:Math.max(10,Math.round(window.innerWidth/2)),y:Math.max(10,Math.round(window.innerHeight/2))})",
                 5'000, ctx.stop)) {
    const auto p = parseJsEvalPayload(*vp);
    if (p.is_object()) {
      x = readJsonDouble(p, "x", x);
      y = readJsonDouble(p, "y", y);
    }
  }

  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Scroll;
    cue.has_point = true;
    cue.x = x;
    cue.y = y;
    cue.scroll_dx = dx;
    cue.scroll_dy = dy;
    cue.label = dir;
    emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
  }
  nlohmann::json ev = {{"type", "mouseWheel"}, {"x", x}, {"y", y}, {"deltaX", dx}, {"deltaY", dy}};
  if (auto r = (*bridge)->callCdp(ctx.session_id, tab_id, "Input.dispatchMouseEvent", ev.dump(), cfg.timeout_ms, ctx.stop); !r) {
    return {r.error().code + ": " + r.error().message, true};
  }
  // 等待两帧合成提交后再读取 scrollY，避免惯性/合成器延迟返回旧位置
  std::string suffix;
  nlohmann::json read_pos = {
      {"expression",
       "new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(()=>r(JSON.stringify("
       "{y:Math.round(window.scrollY),maxY:Math.max(0,(document.documentElement.scrollHeight||0)-window.innerHeight)})))))"},
      {"awaitPromise", true},
      {"returnByValue", true},
  };
  if (auto pos = (*bridge)->callCdp(ctx.session_id, tab_id, "Runtime.evaluate", read_pos.dump(), 5'000, ctx.stop)) {
    const auto parsed = nlohmann::json::parse(*pos, nullptr, false);
    if (parsed.is_object() && parsed.contains("result") && parsed["result"].is_object() &&
        parsed["result"].contains("value") && parsed["result"]["value"].is_string()) {
      const auto p = nlohmann::json::parse(parsed["result"]["value"].get_ref<const std::string&>(), nullptr, false);
      if (p.is_object()) suffix = " (scrollY=" + std::to_string(llm::jsonIntOr(p, "y", 0)) + "/" + std::to_string(llm::jsonIntOr(p, "maxY", 0)) + ")";
    }
  }
  return {"Scrolled " + dir + " by " + std::to_string(amount) + "px" + suffix + ".", false};
}

agent::ToolResult execScreenshot(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Observe)) return *gate;
  const auto cfg = st.config();
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  auto page_url = verifyActiveTabPolicy(**bridge, ctx.session_id, tab_id, cfg, ctx.stop);
  if (!page_url) return {page_url.error().code + ": " + page_url.error().message, true};

  const bool full_page = llm::jsonBoolOr(args, "full_page", false);
  nlohmann::json params = {{"format", "png"}};
  if (full_page) {
    params["captureBeyondViewport"] = true;
    // CDP captureBeyondViewport 需配合 clip 矩形才会突破当前视口高度截取整页
    if (auto met = (*bridge)->callCdp(ctx.session_id, tab_id, "Page.getLayoutMetrics", "{}", cfg.timeout_ms, ctx.stop)) {
      const auto mj = nlohmann::json::parse(*met, nullptr, false);
      const auto& cs = (mj.is_object() && mj.contains("cssContentSize") && mj["cssContentSize"].is_object())
                           ? mj["cssContentSize"]
                           : ((mj.is_object() && mj.contains("contentSize") && mj["contentSize"].is_object())
                                  ? mj["contentSize"] : nlohmann::json{});
      const double csw = readJsonDouble(cs, "width", 0.0);
      const double csh = readJsonDouble(cs, "height", 0.0);
      if (csw > 0.0 && csh > 0.0) {
        params["clip"] = {{"x", 0.0}, {"y", 0.0}, {"width", std::clamp(csw, 1.0, 16384.0)},
                          {"height", std::clamp(csh, 1.0, 16384.0)}, {"scale", 1.0}};
      }
    }
  }
  auto res = (*bridge)->callCdp(ctx.session_id, tab_id, "Page.captureScreenshot", params.dump(), cfg.timeout_ms, ctx.stop);
  if (!res) return {res.error().code + ": " + res.error().message, true};
  const auto parsed = nlohmann::json::parse(*res, nullptr, false);
  if (!parsed.is_object() || !parsed.contains("data") || !parsed["data"].is_string()) {
    return {"BROWSER_SCREENSHOT_ERROR: CDP did not return PNG image data", true};
  }
  const auto png_bytes = decodeBase64Bytes(parsed["data"].get_ref<const std::string&>());
  int w = 0, h = 0;
  if (!readPngDimensions(png_bytes, w, h)) return {"BROWSER_SCREENSHOT_ERROR: Invalid PNG payload", true};

  agent::ToolResult tr;
  nlohmann::json meta = {{"cardType", "browser_screenshot"}, {"width", w}, {"height", h},
                         {"fullPage", full_page}, {"url", *page_url}};
  if (!full_page) {
    if (auto mk = st.recentClickMarker(ctx.session_id, tab_id)) {
      meta["marker_nx"] = mk->nx;
      meta["marker_ny"] = mk->ny;
      meta["marker_action"] = mk->action;
    }
  }
  if (ctx.attachments) {
    if (auto stored = ctx.attachments->putBytes(png_bytes)) {
      const std::string canonical_id = compat::canonicalAttachmentId(stored.value());
      meta["attachmentId"] = canonical_id;
      if (ctx.model_supports_images) {
        llm::ContentBlock img{llm::ContentBlock::Type::Image};
        img.image_hash = canonical_id;
        img.image_media_type = "image/png";
        img.file_bytes = static_cast<int64_t>(png_bytes.size());
        img.image_width = w;
        img.image_height = h;
        tr.extra_blocks.push_back(std::move(img));
      }
    }
  }
  tr.output = "Captured browser screenshot (" + std::to_string(w) + "x" + std::to_string(h) +
              ", " + std::to_string(png_bytes.size()) + " bytes).";
  if (!ctx.model_supports_images) {
    tr.output += " Note: the active model does not support image input; use browser_snapshot to inspect page content.";
  }
  tr.meta = std::move(meta);
  return tr;
}

agent::ToolResult execWait(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  const std::string sel = llm::jsonStrOr(args, "selector"), txt = llm::jsonStrOr(args, "text");
  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Wait;
    cue.label = !txt.empty() ? utf::capUtf8Prefix(txt, 24) : utf::capUtf8Prefix(sel, 24);
    emitVisualCue(**bridge, st.config(), ctx, tab_id, cue);
  }
  const std::stop_token ctrl_stop = (*bridge)->sessionControlStopToken(ctx.session_id);
  auto sleepInterruptible = [&](int64_t total_ms) -> int {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(total_ms);
    while (std::chrono::steady_clock::now() < end) {
      if (ctrl_stop.stop_requested()) return 2;
      if (ctx.stop.stop_requested()) return 1;
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    if (ctrl_stop.stop_requested()) return 2;
    return ctx.stop.stop_requested() ? 1 : 0;
  };
  if (sel.empty() && txt.empty()) {
    const int64_t ms = std::clamp<int64_t>(llm::jsonIntOr(args, "ms", 1000), 50, 15'000);
    const int st_res = sleepInterruptible(ms);
    if (st_res == 2) return {"USER_INTERRUPTED: User stopped browser automation", true};
    if (st_res != 0) return {"BROWSER_CANCELLED: Wait cancelled", true};
    return {"Waited " + std::to_string(ms) + "ms.", false};
  }
  const int64_t timeout = std::clamp<int64_t>(llm::jsonIntOr(args, "timeout_ms", 10'000), 500, 60'000);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  // 穿透开放 Shadow DOM 与同源 iframe 检查元素可见性或可见文本
  const std::string script =
      "((p)=>{"
      "const isVis=(el,w)=>{if(!el)return false;const s=w.getComputedStyle(el);if(!s||s.display==='none'||s.visibility==='hidden'||parseFloat(s.opacity)===0)return false;const r=el.getBoundingClientRect();return r.width>0.5&&r.height>0.5;};"
      "const findSel=(root,w,d)=>{if(!root||d>3)return null;let m=null;try{m=root.querySelector(p.sel);}catch(_){return'invalid';}if(m&&isVis(m,w))return m;"
      "const all=root.querySelectorAll?root.querySelectorAll('*'):[];for(const n of all){if(n.shadowRoot){const s=findSel(n.shadowRoot,w,d+1);if(s)return s;}"
      "if(n.tagName==='IFRAME'){try{if(n.contentDocument&&n.contentWindow){const f=findSel(n.contentDocument,n.contentWindow,d+1);if(f)return f;}}catch(_){}}}return null;};"
      "const hasTxt=(doc,d)=>{if(!doc||d>3)return false;if(((doc.body&&doc.body.innerText)||'').includes(p.txt))return true;"
      "for(const fr of doc.querySelectorAll('iframe')){try{if(fr.contentDocument&&hasTxt(fr.contentDocument,d+1))return true;}catch(_){}}return false;};"
      "if(p.sel){const r=findSel(document,window,0);if(r==='invalid')return'invalid';if(!r)return'false';}"
      "if(p.txt&&!hasTxt(document,0))return'false';return'true';})(" +
      nlohmann::json{{"sel", sel}, {"txt", txt}}.dump() + ")";
  while (std::chrono::steady_clock::now() < deadline) {
    if (ctrl_stop.stop_requested()) return {"USER_INTERRUPTED: User stopped browser automation", true};
    if (ctx.stop.stop_requested()) return {"BROWSER_CANCELLED: Wait cancelled", true};
    auto r = (*bridge)->evalJs(ctx.session_id, tab_id, script, 5'000, ctx.stop);
    if (!r) return {r.error().code + ": " + r.error().message, true};
    if (r->find("invalid") != std::string::npos) return {"BROWSER_INVALID_SELECTOR: Invalid CSS selector", true};
    if (r->find("true") != std::string::npos) return {"Condition matched.", false};
    const int st_res = sleepInterruptible(160);
    if (st_res == 2) return {"USER_INTERRUPTED: User stopped browser automation", true};
    if (st_res != 0) return {"BROWSER_CANCELLED: Wait cancelled", true};
  }
  return {"BROWSER_WAIT_TIMEOUT: Timed out waiting for condition", true};
}

agent::ToolResult execEval(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  if (auto gate = checkBrowserControlGate(**bridge, ctx, BrowserGateAccess::Mutating)) return *gate;
  const auto cfg = st.config();
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  auto policy = verifyActiveTabPolicy(**bridge, ctx.session_id, tab_id, cfg, ctx.stop);
  if (!policy) return {policy.error().code + ": " + policy.error().message, true};

  const std::string expr = llm::jsonStrOr(args, "expression");
  if (expr.empty()) return {"BROWSER_INVALID_ARGS: expression is required", true};
  {
    BrowserVisualCue cue;
    cue.action = BrowserVisualAction::Eval;
    emitVisualCue(**bridge, cfg, ctx, tab_id, cue);
  }
  nlohmann::json params = {{"expression", expr}, {"awaitPromise", true}, {"returnByValue", true}, {"userGesture", true}};
  auto res = (*bridge)->callCdp(ctx.session_id, tab_id, "Runtime.evaluate", params.dump(), cfg.timeout_ms, ctx.stop);
  if (!res) return {res.error().code + ": " + res.error().message, true};
  const auto parsed = nlohmann::json::parse(*res, nullptr, false);
  if (parsed.is_object() && parsed.contains("exceptionDetails")) {
    return {"BROWSER_JS_EXCEPTION: " + utf::capUtf8Prefix(parsed["exceptionDetails"].dump(), 4096), true};
  }
  std::string val_str = "undefined";
  if (parsed.is_object() && parsed.contains("result") && parsed["result"].is_object()) {
    const auto& r = parsed["result"];
    if (r.contains("value")) val_str = r["value"].is_string() ? r["value"].get<std::string>() : r["value"].dump(2);
    else if (r.contains("unserializableValue") && r["unserializableValue"].is_string()) val_str = r["unserializableValue"].get<std::string>();
    else if (r.contains("description") && r["description"].is_string()) val_str = r["description"].get<std::string>();
    else if (llm::jsonStrOr(r, "type") != "undefined") val_str = r.dump(2);
  }
  if (val_str.size() > 64u * 1024u) val_str = utf::capUtf8Prefix(val_str, 64u * 1024u) + "\n...(truncated)";
  return {std::string(kUntrustedNotice) + "\n\n" + val_str, false};
}

agent::ToolResult execTabs(BrowserPluginState& st, const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
  auto bridge = requireBridgeAndSession(st, ctx);
  if (!bridge) return {bridge.error().code + ": " + bridge.error().message, true};
  const auto cfg = st.config();
  const std::string action = toLowerAscii(llm::jsonStrOr(args, "action", "list"));
  const bool is_list = (action == "list" || action.empty());
  if (auto gate = checkBrowserControlGate(**bridge, ctx, is_list ? BrowserGateAccess::ReadOnly : BrowserGateAccess::Mutating)) {
    return *gate;
  }
  if (!is_list) st.clearClickMarker(ctx.session_id);
  const std::string tab_id = llm::jsonStrOr(args, "tab_id");
  auto tabJsonResult = [](const std::string& id, const std::string& url, const std::string& title,
                          const BrowserViewportSpec& vp) -> agent::ToolResult {
    nlohmann::json out = {{"tab_id", id}, {"url", url}, {"title", title}, {"viewport", viewportToJson(vp)}};
    return {out.dump(2), false, out};
  };
  if (action == "list" || action.empty()) {
    auto tabs = (*bridge)->listTabs(ctx.session_id, ctx.stop);
    if (!tabs) return {tabs.error().code + ": " + tabs.error().message, true};
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& t : *tabs) {
      arr.push_back({{"tab_id", t.tab_id}, {"url", t.url}, {"title", t.title}, {"active", t.active},
                     {"loading", t.loading}, {"can_go_back", t.can_go_back}, {"can_go_forward", t.can_go_forward},
                     {"viewport", viewportToJson(t.viewport)}});
    }
    return {arr.dump(2), false, arr};
  }
  if (action == "new") {
    const std::string raw_url = trimAscii(llm::jsonStrOr(args, "url"));
    std::string valid_url;
    if (!raw_url.empty()) {
      auto v = validateBrowserUrl(raw_url, cfg);
      if (!v) return {v.error().code + ": " + v.error().message, true};
      valid_url = *v;
    }
    // 参数校验前置，避免非法 viewport 泄漏空白页签
    auto parsed_vp = parseViewportParam(args, false);
    if (!parsed_vp) return {parsed_vp.error().code + ": " + parsed_vp.error().message, true};
    auto created = (*bridge)->ensureTab(ctx.session_id, {}, true, cfg.auto_open_dock, ctx.stop);
    if (!created) return {created.error().code + ": " + created.error().message, true};
    const std::optional<BrowserViewportSpec> init_vp =
        parsed_vp->has_value()
            ? *parsed_vp
            : (cfg.default_viewport.active() ? std::optional<BrowserViewportSpec>(cfg.default_viewport) : std::nullopt);
    if (!valid_url.empty()) {
      auto nav = (*bridge)->navigate(ctx.session_id, created->tab_id, valid_url, false, cfg.timeout_ms, ctx.stop, init_vp);
      if (!nav) return {nav.error().code + ": " + nav.error().message, true};
      if (auto policy = validatePageUrlPolicy(nav->url, cfg); !policy) {
        return {policy.error().code + ": Redirected to blocked URL: " + policy.error().message, true};
      }
      nlohmann::json out = {{"tab_id", nav->tab_id}, {"url", nav->url}, {"title", nav->title},
                            {"viewport", viewportToJson(nav->viewport)}};
      return {out.dump(2), false, out};
    }
    BrowserViewportSpec final_vp = created->viewport;
    if (init_vp.has_value()) {
      if (auto vr = (*bridge)->setViewport(ctx.session_id, created->tab_id, *init_vp, false, ctx.stop)) {
        final_vp = vr->viewport;
      }
    }
    nlohmann::json out = {{"tab_id", created->tab_id}, {"url", created->url}, {"title", created->title},
                          {"viewport", viewportToJson(final_vp)}};
    return {out.dump(2), false, out};
  }
  if (action == "select") {
    if (tab_id.empty()) return {"BROWSER_INVALID_ARGS: tab_id is required for select", true};
    auto sel = (*bridge)->selectTab(ctx.session_id, tab_id, ctx.stop);
    return sel ? tabJsonResult(sel->tab_id, sel->url, sel->title, sel->viewport)
               : agent::ToolResult{sel.error().code + ": " + sel.error().message, true};
  }
  if (action == "back" || action == "forward" || action == "reload") {
    auto nav = (action == "back") ? (*bridge)->goBack(ctx.session_id, tab_id, cfg.timeout_ms, ctx.stop)
             : (action == "forward" ? (*bridge)->goForward(ctx.session_id, tab_id, cfg.timeout_ms, ctx.stop)
                                    : (*bridge)->reload(ctx.session_id, tab_id, cfg.timeout_ms, ctx.stop));
    return nav ? tabJsonResult(nav->tab_id, nav->url, nav->title, nav->viewport)
               : agent::ToolResult{nav.error().code + ": " + nav.error().message, true};
  }
  if (action == "close") {
    auto cl = (*bridge)->closeTab(ctx.session_id, tab_id, ctx.stop);
    return cl ? agent::ToolResult{"Closed browser tab.", false} : agent::ToolResult{cl.error().code + ": " + cl.error().message, true};
  }
  return {"BROWSER_INVALID_ACTION: Unsupported action '" + action + "'", true};
}

}  // namespace dsh::plugin::browser_use_plugin_detail
