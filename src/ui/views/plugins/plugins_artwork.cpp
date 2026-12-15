#include "ui/views/plugins/connector_preview_image.h"
#include "ui/views/plugins/plugins_views.h"

#include "el/gfx/image.h"
#include "el/gfx/svg_doc.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

#define DSH_DECL_ASSET(name) extern const uint8_t name[]; extern const size_t name##Size
#define DSH_DECL_PREVIEW(stem) DSH_DECL_ASSET(kConnPreview##stem##Png); DSH_DECL_ASSET(kConnPreview##stem##ZhPng)
#define DSH_DECL_PLUGIN_PREVIEW(stem) \
  DSH_DECL_ASSET(kPluginPreview##stem##Png); \
  DSH_DECL_ASSET(kPluginPreview##stem##ZhPng)

// 由 src/ui/CMakeLists.txt 经 EmbedBinary.cmake 嵌入的插件图标与 2× 预览图
DSH_DECL_ASSET(kConnIconConnectorsPng);
DSH_DECL_ASSET(kConnIconFeishuSvg);
DSH_DECL_ASSET(kConnIconWecomSvg);
DSH_DECL_ASSET(kConnIconDingtalkSvg);
DSH_DECL_ASSET(kConnIconTencentMeetingSvg);
DSH_DECL_ASSET(kConnIconNotionSvg);
DSH_DECL_ASSET(kConnIconTencentDocsSvg);
DSH_DECL_ASSET(kConnIconLinearSvg);
DSH_DECL_PREVIEW(Connectors);
DSH_DECL_PREVIEW(Feishu);
DSH_DECL_PREVIEW(Wecom);
DSH_DECL_PREVIEW(Dingtalk);
DSH_DECL_PREVIEW(TencentMeeting);
DSH_DECL_PREVIEW(Notion);
DSH_DECL_PREVIEW(TencentDocs);
DSH_DECL_PREVIEW(Linear);
DSH_DECL_PLUGIN_PREVIEW(ComputerUse);
DSH_DECL_PLUGIN_PREVIEW(AutoReview);
DSH_DECL_PLUGIN_PREVIEW(BadgeSkill);
DSH_DECL_PLUGIN_PREVIEW(CotTranslation);
DSH_DECL_PLUGIN_PREVIEW(Forge);
DSH_DECL_PLUGIN_PREVIEW(PluginMarket);
DSH_DECL_PLUGIN_PREVIEW(Ralph);
DSH_DECL_PLUGIN_PREVIEW(SessionAutoResume);
DSH_DECL_PLUGIN_PREVIEW(SessionInspector);
DSH_DECL_PLUGIN_PREVIEW(SessionSearch);
DSH_DECL_PLUGIN_PREVIEW(SessionTitles);
DSH_DECL_PLUGIN_PREVIEW(TerminalTools);
DSH_DECL_PLUGIN_PREVIEW(Timeline);
DSH_DECL_PLUGIN_PREVIEW(VoiceInput);

#undef DSH_DECL_PLUGIN_PREVIEW
#undef DSH_DECL_PREVIEW
#undef DSH_DECL_ASSET

namespace {

struct SvgGradientDef {
  std::string id;
  bool user_space = false;
  float x1 = 0.f;
  float y1 = 0.f;
  float x2 = 1.f;
  float y2 = 0.f;
  bool x1_pct = true;
  bool y1_pct = true;
  bool x2_pct = true;
  bool y2_pct = true;
  el::GradientStop stops[4]{};
  uint8_t stop_count = 0;
};

// 支持 <linearGradient> 渐变的 SVG 缓存项：将 url(#id) 映射为哨兵色交由 SvgDocument 解析继承关系，绘制时还原为硬件线性渐变
struct RichSvgArtwork {
  el::SvgDocument doc;
  std::vector<SvgGradientDef> grads;

  void paint(el::Canvas& cv, const el::Rect& dst, el::Color current_col) const;
};

std::string_view trimSv(std::string_view sv) noexcept {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return sv;
}

std::string lowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

float parseFloatVal(std::string_view sv, float fallback, bool* out_pct = nullptr) noexcept {
  sv = trimSv(sv);
  if (out_pct) *out_pct = false;
  if (sv.empty()) return fallback;
  bool pct = false;
  if (sv.back() == '%') {
    pct = true;
    sv.remove_suffix(1);
  }
  if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
  double v = 0.0;
  auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
  if (ec != std::errc{} || ptr == sv.data() || !std::isfinite(v)) return fallback;
  if (out_pct) *out_pct = pct;
  return static_cast<float>(pct ? (v * 0.01) : v);
}

int hexNibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

el::Color parseHexColor(std::string_view raw, el::Color fallback = el::Color(0xFF658EFFu)) noexcept {
  raw = trimSv(raw);
  if (raw.empty() || raw.front() != '#') return fallback;
  if (raw.size() == 4) {
    const int r = hexNibble(raw[1]), g = hexNibble(raw[2]), b = hexNibble(raw[3]);
    if (r >= 0 && g >= 0 && b >= 0) {
      return el::Color(0xFF000000u | (uint32_t(r * 17) << 16) | (uint32_t(g * 17) << 8) | uint32_t(b * 17));
    }
  } else if (raw.size() == 7 || raw.size() == 9) {
    auto byteAt = [&](size_t i) -> int {
      const int hi = hexNibble(raw[i]), lo = hexNibble(raw[i + 1]);
      return (hi >= 0 && lo >= 0) ? (hi * 16 + lo) : -1;
    };
    const int r = byteAt(1), g = byteAt(3), b = byteAt(5);
    const int a = (raw.size() == 9) ? byteAt(7) : 255;
    if (r >= 0 && g >= 0 && b >= 0 && a >= 0) {
      return el::Color((uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b));
    }
  }
  return fallback;
}

std::string_view extractXmlAttr(std::string_view tag_attrs, std::string_view attr_name) noexcept {
  size_t i = 0;
  while (i < tag_attrs.size()) {
    while (i < tag_attrs.size() && std::isspace(static_cast<unsigned char>(tag_attrs[i]))) ++i;
    const size_t ks = i;
    while (i < tag_attrs.size() && tag_attrs[i] != '=' && !std::isspace(static_cast<unsigned char>(tag_attrs[i])) &&
           tag_attrs[i] != '/' && tag_attrs[i] != '>') {
      ++i;
    }
    const std::string_view key = tag_attrs.substr(ks, i - ks);
    while (i < tag_attrs.size() && std::isspace(static_cast<unsigned char>(tag_attrs[i]))) ++i;
    if (i >= tag_attrs.size() || tag_attrs[i] != '=') {
      if (ks == i) ++i;
      continue;
    }
    ++i;
    while (i < tag_attrs.size() && std::isspace(static_cast<unsigned char>(tag_attrs[i]))) ++i;
    std::string_view val;
    if (i < tag_attrs.size() && (tag_attrs[i] == '"' || tag_attrs[i] == '\'')) {
      const char q = tag_attrs[i++];
      const size_t vs = i;
      while (i < tag_attrs.size() && tag_attrs[i] != q) ++i;
      val = tag_attrs.substr(vs, i - vs);
      if (i < tag_attrs.size()) ++i;
    } else {
      const size_t vs = i;
      while (i < tag_attrs.size() && !std::isspace(static_cast<unsigned char>(tag_attrs[i])) && tag_attrs[i] != '>') ++i;
      val = tag_attrs.substr(vs, i - vs);
    }
    if (key.size() == attr_name.size()) {
      bool match = true;
      for (size_t k = 0; k < key.size(); ++k) {
        if (std::tolower(static_cast<unsigned char>(key[k])) !=
            std::tolower(static_cast<unsigned char>(attr_name[k]))) {
          match = false;
          break;
        }
      }
      if (match) return val;
    }
  }
  return {};
}

// 解析 SVG 中的 <linearGradient> 定义并将 url(#id) 替换为哨兵颜色 #FEFDxx，交由 SvgDocument 统一解析图形与层叠属性
RichSvgArtwork buildRichSvgArtwork(std::string_view xml) {
  RichSvgArtwork art;
  const std::string low = lowerAscii(xml);
  size_t pos = 0;
  while (art.grads.size() < 250) {
    const size_t lg = low.find("<lineargradient", pos);
    if (lg == std::string::npos) break;
    const size_t head_end = xml.find('>', lg + 15);
    if (head_end == std::string::npos) break;
    const std::string_view head_attrs = xml.substr(lg + 15, head_end - (lg + 15));
    const bool self_close = !head_attrs.empty() && trimSv(head_attrs).back() == '/';
    const size_t close_lg = self_close ? head_end : low.find("</lineargradient>", head_end + 1);
    if (close_lg == std::string::npos) break;
    pos = self_close ? (head_end + 1) : (close_lg + 17);

    const std::string_view id_sv = trimSv(extractXmlAttr(head_attrs, "id"));
    if (id_sv.empty()) continue;

    SvgGradientDef def;
    def.id = std::string(id_sv);
    def.user_space = (lowerAscii(extractXmlAttr(head_attrs, "gradientUnits")) == "userspaceonuse");
    if (auto v = extractXmlAttr(head_attrs, "x1"); !v.empty()) def.x1 = parseFloatVal(v, 0.f, &def.x1_pct);
    else if (def.user_space) { def.x1 = 0.f; def.x1_pct = false; }
    if (auto v = extractXmlAttr(head_attrs, "y1"); !v.empty()) def.y1 = parseFloatVal(v, 0.f, &def.y1_pct);
    else if (def.user_space) { def.y1 = 0.f; def.y1_pct = false; }
    if (auto v = extractXmlAttr(head_attrs, "x2"); !v.empty()) def.x2 = parseFloatVal(v, 1.f, &def.x2_pct);
    else if (def.user_space) { def.x2 = 36.f; def.x2_pct = false; }
    if (auto v = extractXmlAttr(head_attrs, "y2"); !v.empty()) def.y2 = parseFloatVal(v, 0.f, &def.y2_pct);
    else if (def.user_space) { def.y2 = 0.f; def.y2_pct = false; }

    if (!self_close) {
      const std::string_view body = xml.substr(head_end + 1, close_lg - (head_end + 1));
      const std::string body_low = lowerAscii(body);
      size_t sp = 0;
      while (def.stop_count < 4) {
        const size_t st = body_low.find("<stop", sp);
        if (st == std::string::npos) break;
        const size_t se = body.find('>', st + 5);
        if (se == std::string::npos) break;
        const std::string_view sattrs = body.substr(st + 5, se - (st + 5));
        sp = se + 1;

        float off = (def.stop_count == 0) ? 0.f : 1.f;
        if (auto ov = extractXmlAttr(sattrs, "offset"); !ov.empty()) off = std::clamp(parseFloatVal(ov, off), 0.f, 1.f);
        el::Color col = parseHexColor(extractXmlAttr(sattrs, "stop-color"));
        float stop_op = 1.f;
        if (auto sop = extractXmlAttr(sattrs, "stop-opacity"); !sop.empty()) {
          stop_op = std::clamp(parseFloatVal(sop, 1.f), 0.f, 1.f);
        }
        if (auto st_style = extractXmlAttr(sattrs, "style"); !st_style.empty()) {
          size_t p = 0;
          while (p < st_style.size()) {
            const size_t semi = st_style.find(';', p);
            const std::string_view pair = st_style.substr(p, semi == std::string_view::npos ? st_style.size() - p : semi - p);
            const size_t colon = pair.find(':');
            if (colon != std::string_view::npos) {
              const std::string k = lowerAscii(trimSv(pair.substr(0, colon)));
              const std::string_view val = trimSv(pair.substr(colon + 1));
              if (k == "stop-color") col = parseHexColor(val, col);
              else if (k == "stop-opacity") stop_op = std::clamp(parseFloatVal(val, 1.f), 0.f, 1.f);
            }
            if (semi == std::string_view::npos) break;
            p = semi + 1;
          }
        }
        col = col.withAlpha((static_cast<float>(col.a()) / 255.f) * stop_op);
        def.stops[def.stop_count++] = {off, col};
      }
    }
    if (def.stop_count == 1) {
      def.stops[1] = {1.f, def.stops[0].color};
      def.stop_count = 2;
    }
    if (def.stop_count >= 2) {
      art.grads.push_back(std::move(def));
    }
  }

  if (art.grads.empty()) {
    el::SvgDocument::parse(xml, &art.doc);
    return art;
  }

  std::string rewritten(xml);
  for (size_t idx = 0; idx < art.grads.size(); ++idx) {
    char sentinel[12]{};
    std::snprintf(sentinel, sizeof(sentinel), "#FEFD%02X", static_cast<unsigned>(idx));
    for (const std::string token : {"url(#" + art.grads[idx].id + ")",
                                    "url('#" + art.grads[idx].id + "')",
                                    "url(\"#" + art.grads[idx].id + "\")"}) {
      size_t p = 0;
      while ((p = rewritten.find(token, p)) != std::string::npos) {
        rewritten.replace(p, token.size(), sentinel);
        p += 7;
      }
    }
  }
  el::SvgDocument::parse(rewritten, &art.doc);
  return art;
}

el::Rect computePathBounds(const el::Path& path, const el::Rect& fallback) noexcept {
  const auto& cmds = path.cmds();
  if (cmds.empty()) return fallback;
  float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
  auto acc = [&](el::Point pt) {
    min_x = std::min(min_x, pt.x);
    min_y = std::min(min_y, pt.y);
    max_x = std::max(max_x, pt.x);
    max_y = std::max(max_y, pt.y);
  };
  for (const auto& c : cmds) {
    if (c.kind == el::Path::Kind::MoveTo || c.kind == el::Path::Kind::LineTo) {
      acc(c.pts[0]);
    } else if (c.kind == el::Path::Kind::CubicTo) {
      acc(c.pts[0]);
      acc(c.pts[1]);
      acc(c.pts[2]);
    }
  }
  return (max_x >= min_x && max_y >= min_y) ? el::Rect{min_x, min_y, max_x - min_x, max_y - min_y} : fallback;
}

el::LinearGradient buildShapeLinearGradient(const SvgGradientDef& def,
                                            const el::Path& path,
                                            const el::Rect& vb,
                                            float alpha_mul) noexcept {
  el::LinearGradient g;
  const el::Rect box = def.user_space ? vb : computePathBounds(path, vb);
  auto resolveX = [&](float v, bool pct) {
    return (def.user_space && !pct) ? v : (box.x + v * box.w);
  };
  auto resolveY = [&](float v, bool pct) {
    return (def.user_space && !pct) ? v : (box.y + v * box.h);
  };
  g.start = {resolveX(def.x1, def.x1_pct), resolveY(def.y1, def.y1_pct)};
  g.end = {resolveX(def.x2, def.x2_pct), resolveY(def.y2, def.y2_pct)};
  g.count = def.stop_count;
  for (uint8_t i = 0; i < def.stop_count; ++i) {
    const el::Color base = def.stops[i].color;
    const float a = (static_cast<float>(base.a()) / 255.f) * alpha_mul;
    g.stops[i] = {def.stops[i].pos, base.withAlpha(a)};
  }
  return g;
}

void RichSvgArtwork::paint(el::Canvas& cv, const el::Rect& dst, el::Color current_col) const {
  if (!doc.valid() || dst.empty() || doc.viewBox.w <= 0.f || doc.viewBox.h <= 0.f) return;
  if (grads.empty()) {
    doc.paint(cv, dst, current_col, true);
    return;
  }

  const float k = std::min(dst.w / doc.viewBox.w, dst.h / doc.viewBox.h);
  const float ox = dst.x + (dst.w - doc.viewBox.w * k) * 0.5f;
  const float oy = dst.y + (dst.h - doc.viewBox.h * k) * 0.5f;

  el::Mat3x2 vb_mat{};
  vb_mat.m11 = k;
  vb_mat.m22 = k;
  vb_mat.dx = ox - doc.viewBox.x * k;
  vb_mat.dy = oy - doc.viewBox.y * k;

  cv.pushClip(dst);
  cv.pushTransform(vb_mat);
  for (const el::SvgShape& sh : doc.shapes) {
    const bool has_local = (sh.transform.m11 != 1.f || sh.transform.m12 != 0.f || sh.transform.m21 != 0.f ||
                            sh.transform.m22 != 1.f || sh.transform.dx != 0.f || sh.transform.dy != 0.f);
    if (has_local) cv.pushTransform(sh.transform);

    // 渐变分支与纯色分支均确保透传 SvgShape::fillRule（如腾讯会议 SVG 的 fill-rule="evenodd"）
    auto resolveFillPath = [&](el::Path& scratch) -> const el::Path& {
      if (sh.path.fillRule() == sh.fillRule) return sh.path;
      scratch = sh.path;
      scratch.setFillRule(sh.fillRule);
      return scratch;
    };

    if (sh.hasFill) {
      const float alpha_mul = sh.fillOpacity * sh.opacity;
      if (!sh.fillCurrentColor && sh.fillColor.r() == 0xFE && sh.fillColor.g() == 0xFD &&
          sh.fillColor.b() < grads.size()) {
        if (alpha_mul > 0.004f) {
          el::Path fill_copy;
          const el::Path& fill_path = resolveFillPath(fill_copy);
          cv.fillPathGradient(fill_path,
                              buildShapeLinearGradient(grads[sh.fillColor.b()], fill_path, doc.viewBox, alpha_mul));
        }
      } else {
        const el::Color base = sh.fillCurrentColor ? current_col : sh.fillColor;
        const float a = (static_cast<float>(base.a()) / 255.f) * alpha_mul;
        if (a > 0.004f) {
          el::Path fill_copy;
          cv.fillPath(resolveFillPath(fill_copy), base.withAlpha(a));
        }
      }
    }

    if (sh.hasStroke && sh.strokeWidth > 0.f) {
      const float alpha_mul = sh.strokeOpacity * sh.opacity;
      if (!sh.strokeCurrentColor && sh.strokeColor.r() == 0xFE && sh.strokeColor.g() == 0xFD &&
          sh.strokeColor.b() < grads.size()) {
        const auto& gd = grads[sh.strokeColor.b()];
        const el::Color mid = gd.stops[0].color.mix(gd.stops[gd.stop_count - 1].color, 0.5f);
        const float a = (static_cast<float>(mid.a()) / 255.f) * alpha_mul;
        if (a > 0.004f) cv.strokePath(sh.path, mid.withAlpha(a), sh.strokeWidth);
      } else {
        const el::Color base = sh.strokeCurrentColor ? current_col : sh.strokeColor;
        const float a = (static_cast<float>(base.a()) / 255.f) * alpha_mul;
        if (a > 0.004f) cv.strokePath(sh.path, base.withAlpha(a), sh.strokeWidth);
      }
    }

    if (has_local) cv.popTransform();
  }
  cv.popTransform();
  cv.popClip();
}

std::shared_ptr<const RichSvgArtwork> cachedBuiltinSvg(const char* key, std::string_view xml) {
  static std::mutex mu;
  static std::unordered_map<std::string, std::shared_ptr<const RichSvgArtwork>> cache;
  std::scoped_lock lk(mu);
  if (auto it = cache.find(key); it != cache.end()) return it->second;
  auto built = std::make_shared<const RichSvgArtwork>(buildRichSvgArtwork(xml));
  return cache.emplace(key, std::move(built)).first->second;
}

std::string decodeBase64(std::string_view in) {
  std::string out;
  out.reserve((in.size() * 3) / 4);
  uint32_t val = 0;
  int valb = -8;
  for (unsigned char c : in) {
    if (std::isspace(c)) continue;
    int d = -1;
    if (c >= 'A' && c <= 'Z') d = c - 'A';
    else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
    else if (c >= '0' && c <= '9') d = c - '0' + 52;
    else if (c == '+' || c == '-') d = 62;
    else if (c == '/' || c == '_') d = 63;
    else if (c == '=') break;
    if (d < 0) continue;
    val = (val << 6) | static_cast<uint32_t>(d);
    valb += 6;
    if (valb >= 0) {
      out.push_back(static_cast<char>((val >> valb) & 0xFF));
      valb -= 8;
    }
  }
  return out;
}

std::string decodePercentUri(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      const int hi = hexNibble(in[i + 1]);
      const int lo = hexNibble(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(in[i]);
  }
  return out;
}

// 解析自定义插件 icon 字段（支持内联 <svg ...> 与 Data URI），以引用计数持有缓存项保证绘制期零悬垂
std::shared_ptr<const RichSvgArtwork> tryResolveCustomIconSvg(std::string_view icon_name) {
  const std::string_view trimmed = trimSv(icon_name);
  if (trimmed.empty() || trimmed.size() > 262144) return nullptr;

  const bool is_inline = (trimmed.starts_with("<svg") || trimmed.starts_with("<?xml"));
  const bool is_data_uri = lowerAscii(trimmed.substr(0, std::min<size_t>(trimmed.size(), 19))) == "data:image/svg+xml";
  if (!is_inline && !is_data_uri) return nullptr;

  static std::mutex custom_cache_mu;
  static std::unordered_map<std::string, std::shared_ptr<const RichSvgArtwork>> custom_cache;
  const std::string key(trimmed);
  {
    std::scoped_lock lk(custom_cache_mu);
    if (auto it = custom_cache.find(key); it != custom_cache.end()) {
      return (it->second && it->second->doc.valid()) ? it->second : nullptr;
    }
  }

  std::string xml;
  if (is_inline) {
    xml.assign(trimmed);
  } else {
    const size_t comma = trimmed.find(',');
    if (comma == std::string_view::npos) return nullptr;
    const std::string meta = lowerAscii(trimmed.substr(0, comma));
    const std::string_view payload = trimmed.substr(comma + 1);
    xml = (meta.find(";base64") != std::string::npos) ? decodeBase64(payload) : decodePercentUri(payload);
  }

  auto built = std::make_shared<const RichSvgArtwork>(buildRichSvgArtwork(xml));
  std::scoped_lock lk(custom_cache_mu);
  if (custom_cache.size() >= 256) custom_cache.clear();
  auto& slot = custom_cache[key];
  if (!slot) slot = std::move(built);
  return (slot && slot->doc.valid()) ? slot : nullptr;
}

// 绘制原版 PluginArtworkSubagent（双层半透明渐变圆角方块，用于 subagent / codex / claude-code 与组件行）
void paintSubagentArtwork(el::Canvas& cv, const el::Rect& r) {
  const float sx = r.w / 36.f;
  const float sy = r.h / 36.f;
  const float s = (sx < sy) ? sx : sy;
  const float ox = r.x + (r.w - 36.f * s) * 0.5f;
  const float oy = r.y + (r.h - 36.f * s) * 0.5f;

  const el::Rect br{ox + 14.99f * s, oy + 15.19f * s, 12.24f * s, 12.24f * s};
  cv.fillRoundRectGradient(
      br, 2.f * s,
      el::LinearGradient::vertical(br, el::Color(0xCC45E7A4u), el::Color(0xCC05909Du)));

  const el::Rect tl{ox + 8.87f * s, oy + 9.07f * s, 12.24f * s, 12.24f * s};
  cv.fillRoundRectGradient(
      tl, 2.f * s,
      el::LinearGradient::vertical(tl, el::Color(0xCC69B9FFu), el::Color(0xCC324DE2u)));
}

// 插件静态预览资源统一表（连接器 + 自动电脑操作，零拷贝引用只读段字节，规避 SIOF）
struct ConnectorAssetSpec {
  std::string_view plugin_id;
  const char* svg_key;  // 非空为 36×36 矢量 SVG，空则走独立图标分支
  const uint8_t* svg_data;
  size_t svg_size;
  const uint8_t* preview_en;
  size_t preview_en_size;
  const uint8_t* preview_zh;
  size_t preview_zh_size;
};

const std::array<ConnectorAssetSpec, 22>& connectorAssetTable() noexcept {
  static const std::array<ConnectorAssetSpec, 22> kTable = {{
      {"connectors", nullptr, nullptr, 0u, kConnPreviewConnectorsPng, kConnPreviewConnectorsPngSize,
       kConnPreviewConnectorsZhPng, kConnPreviewConnectorsZhPngSize},
      {"feishu", "art_conn_feishu", kConnIconFeishuSvg, kConnIconFeishuSvgSize, kConnPreviewFeishuPng,
       kConnPreviewFeishuPngSize, kConnPreviewFeishuZhPng, kConnPreviewFeishuZhPngSize},
      {"wecom", "art_conn_wecom", kConnIconWecomSvg, kConnIconWecomSvgSize, kConnPreviewWecomPng,
       kConnPreviewWecomPngSize, kConnPreviewWecomZhPng, kConnPreviewWecomZhPngSize},
      {"dingtalk", "art_conn_dingtalk", kConnIconDingtalkSvg, kConnIconDingtalkSvgSize, kConnPreviewDingtalkPng,
       kConnPreviewDingtalkPngSize, kConnPreviewDingtalkZhPng, kConnPreviewDingtalkZhPngSize},
      {"tencent-meeting", "art_conn_tencent_meeting", kConnIconTencentMeetingSvg, kConnIconTencentMeetingSvgSize,
       kConnPreviewTencentMeetingPng, kConnPreviewTencentMeetingPngSize, kConnPreviewTencentMeetingZhPng,
       kConnPreviewTencentMeetingZhPngSize},
      {"notion", "art_conn_notion", kConnIconNotionSvg, kConnIconNotionSvgSize, kConnPreviewNotionPng,
       kConnPreviewNotionPngSize, kConnPreviewNotionZhPng, kConnPreviewNotionZhPngSize},
      {"tencent-docs", "art_conn_tencent_docs", kConnIconTencentDocsSvg, kConnIconTencentDocsSvgSize,
       kConnPreviewTencentDocsPng, kConnPreviewTencentDocsPngSize, kConnPreviewTencentDocsZhPng,
       kConnPreviewTencentDocsZhPngSize},
      {"linear", "art_conn_linear", kConnIconLinearSvg, kConnIconLinearSvgSize, kConnPreviewLinearPng,
       kConnPreviewLinearPngSize, kConnPreviewLinearZhPng, kConnPreviewLinearZhPngSize},
      {"computer-use", nullptr, nullptr, 0u, kPluginPreviewComputerUsePng, kPluginPreviewComputerUsePngSize,
       kPluginPreviewComputerUseZhPng, kPluginPreviewComputerUseZhPngSize},
      {"auto-review", nullptr, nullptr, 0u, kPluginPreviewAutoReviewPng, kPluginPreviewAutoReviewPngSize,
       kPluginPreviewAutoReviewZhPng, kPluginPreviewAutoReviewZhPngSize},
      {"badge-skill", nullptr, nullptr, 0u, kPluginPreviewBadgeSkillPng, kPluginPreviewBadgeSkillPngSize,
       kPluginPreviewBadgeSkillZhPng, kPluginPreviewBadgeSkillZhPngSize},
      {"cot-translation", nullptr, nullptr, 0u, kPluginPreviewCotTranslationPng, kPluginPreviewCotTranslationPngSize,
       kPluginPreviewCotTranslationZhPng, kPluginPreviewCotTranslationZhPngSize},
      {"forge", nullptr, nullptr, 0u, kPluginPreviewForgePng, kPluginPreviewForgePngSize,
       kPluginPreviewForgeZhPng, kPluginPreviewForgeZhPngSize},
      {"plugin-market", nullptr, nullptr, 0u, kPluginPreviewPluginMarketPng, kPluginPreviewPluginMarketPngSize,
       kPluginPreviewPluginMarketZhPng, kPluginPreviewPluginMarketZhPngSize},
      {"ralph", nullptr, nullptr, 0u, kPluginPreviewRalphPng, kPluginPreviewRalphPngSize,
       kPluginPreviewRalphZhPng, kPluginPreviewRalphZhPngSize},
      {"session-auto-resume", nullptr, nullptr, 0u, kPluginPreviewSessionAutoResumePng, kPluginPreviewSessionAutoResumePngSize,
       kPluginPreviewSessionAutoResumeZhPng, kPluginPreviewSessionAutoResumeZhPngSize},
      {"session-inspector", nullptr, nullptr, 0u, kPluginPreviewSessionInspectorPng, kPluginPreviewSessionInspectorPngSize,
       kPluginPreviewSessionInspectorZhPng, kPluginPreviewSessionInspectorZhPngSize},
      {"session-search", nullptr, nullptr, 0u, kPluginPreviewSessionSearchPng, kPluginPreviewSessionSearchPngSize,
       kPluginPreviewSessionSearchZhPng, kPluginPreviewSessionSearchZhPngSize},
      {"session-titles", nullptr, nullptr, 0u, kPluginPreviewSessionTitlesPng, kPluginPreviewSessionTitlesPngSize,
       kPluginPreviewSessionTitlesZhPng, kPluginPreviewSessionTitlesZhPngSize},
      {"terminal-tools", nullptr, nullptr, 0u, kPluginPreviewTerminalToolsPng, kPluginPreviewTerminalToolsPngSize,
       kPluginPreviewTerminalToolsZhPng, kPluginPreviewTerminalToolsZhPngSize},
      {"timeline", nullptr, nullptr, 0u, kPluginPreviewTimelinePng, kPluginPreviewTimelinePngSize,
       kPluginPreviewTimelineZhPng, kPluginPreviewTimelineZhPngSize},
      {"voice-input", nullptr, nullptr, 0u, kPluginPreviewVoiceInputPng, kPluginPreviewVoiceInputPngSize,
       kPluginPreviewVoiceInputZhPng, kPluginPreviewVoiceInputZhPngSize},
  }};
  return kTable;
}

int findConnectorAssetIndex(std::string_view plugin_id) noexcept {
  const auto& table = connectorAssetTable();
  for (size_t i = 0; i < table.size(); ++i) {
    if (table[i].plugin_id == plugin_id) return static_cast<int>(i);
  }
  return -1;
}

// 懒解码 connectors-72.png（2× 72×72 透明 PNG，约 20 KiB），自动应对窗口切换与 D2D 设备重建
el::ImageRef acquireConnectorsIconBitmap() {
  el::ImageStore* store = el::imagesOrNull();
  if (!store) return {};
  static std::mutex mu;
  static el::ImageStore* bound_store = nullptr;
  static el::ImageHandle handle{};

  std::scoped_lock lk(mu);
  if (bound_store != store) {
    handle = {};
    bound_store = store;
  }
  if (handle.valid()) {
    if (el::ImageRef ref = store->acquireHandle(handle); ref.valid()) return ref;
    handle = {};
  }
  handle = store->create(kConnIconConnectorsPng, kConnIconConnectorsPngSize);
  if (!handle.valid()) return {};
  el::ImageRef ref = store->acquireHandle(handle);
  if (!ref.valid()) {
    store->release(handle);
    handle = {};
  }
  return ref;
}

// 连接器 2× 预览图严格 2 槽 LRU 缓存：单张 1280×600 RGBA ≈ 2.93 MiB，峰值 <= 5.86 MiB，保护 ImageStore 32 MiB 预算
class ConnectorPreviewCache {
 public:
  static constexpr size_t kMaxSlots = 2;

  el::ImageRef acquire(int asset_index, bool english) {
    const auto& table = connectorAssetTable();
    if (asset_index < 0 || static_cast<size_t>(asset_index) >= table.size()) return {};
    el::ImageStore* store = el::imagesOrNull();
    if (!store) return {};

    std::scoped_lock lk(mu_);
    syncStoreLocked(store);

    // 切语言立即归还旧语言槽位预算，避免双语残留挤占 32 MiB 共享池
    std::erase_if(slots_, [&](const Slot& s) {
      if (s.english == english) return false;
      if (s.handle.valid()) store->release(s.handle);
      return true;
    });

    // 命中槽位前校验 acquireHandle 有效性：有效则提升为 MRU，设备重置失效则移除后无缝重解码
    for (size_t i = 0; i < slots_.size(); ++i) {
      if (slots_[i].asset_index != asset_index || slots_[i].english != english) continue;
      if (el::ImageRef ref = store->acquireHandle(slots_[i].handle); ref.valid()) {
        if (i != 0) std::rotate(slots_.begin(), slots_.begin() + static_cast<std::ptrdiff_t>(i),
                                slots_.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return ref;
      }
      slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(i));
      break;
    }

    // 解码新图前淘汰最久未用槽位，确保峰值常驻严格不超过 2 槽
    while (slots_.size() >= kMaxSlots) {
      if (slots_.back().handle.valid()) store->release(slots_.back().handle);
      slots_.pop_back();
    }

    const ConnectorAssetSpec& spec = table[static_cast<size_t>(asset_index)];
    const uint8_t* png_data = english ? spec.preview_en : spec.preview_zh;
    const size_t png_size = english ? spec.preview_en_size : spec.preview_zh_size;
    if (!png_data || png_size == 0) return {};

    el::ImageHandle handle = store->create(png_data, png_size);
    if (!handle.valid()) return {};
    el::ImageRef ref = store->acquireHandle(handle);
    if (!ref.valid()) {
      store->release(handle);
      return {};
    }
    slots_.insert(slots_.begin(), Slot{asset_index, english, handle});
    return ref;
  }

  void releaseAll() {
    el::ImageStore* cur = el::imagesOrNull();
    std::scoped_lock lk(mu_);
    if (cur && cur == bound_store_) {
      for (const Slot& s : slots_) if (s.handle.valid()) cur->release(s.handle);
      for (const el::ImageHandle& h : pending_release_) if (h.valid()) cur->release(h);
      pending_release_.clear();
      pending_store_ = nullptr;
    } else if (!slots_.empty() && bound_store_ != nullptr) {
      // 非窗口绘制上下文调用时延后至同 store 下次访问释放，绝不解引用已销毁的旧 store
      if (pending_store_ != bound_store_) {
        pending_release_.clear();
        pending_store_ = bound_store_;
      }
      for (const Slot& s : slots_) if (s.handle.valid()) pending_release_.push_back(s.handle);
    }
    slots_.clear();
    bound_store_ = nullptr;
  }

 private:
  struct Slot {
    int asset_index = -1;
    bool english = false;
    el::ImageHandle handle{};
  };

  void syncStoreLocked(el::ImageStore* cur) {
    if (pending_store_ != nullptr) {
      if (cur == pending_store_) {
        for (const el::ImageHandle& h : pending_release_) if (h.valid()) cur->release(h);
      }
      pending_release_.clear();
      pending_store_ = nullptr;
    }
    if (bound_store_ != cur) {
      slots_.clear();
      bound_store_ = cur;
    }
  }

  std::mutex mu_;
  el::ImageStore* bound_store_ = nullptr;
  std::vector<Slot> slots_;
  el::ImageStore* pending_store_ = nullptr;
  std::vector<el::ImageHandle> pending_release_;
};

ConnectorPreviewCache& previewCache() {
  static ConnectorPreviewCache cache;
  return cache;
}

// 从原版 dsh 提取的全部官方与实验性插件 36x36 彩色渐变矢量图标
std::pair<const char*, std::string_view> resolvePluginArtworkSvg(std::string_view plugin_id) noexcept {
  if (const int idx = findConnectorAssetIndex(plugin_id); idx >= 0) {
    const ConnectorAssetSpec& spec = connectorAssetTable()[static_cast<size_t>(idx)];
    if (spec.svg_key && spec.svg_data && spec.svg_size > 0) {
      return {spec.svg_key, std::string_view(reinterpret_cast<const char*>(spec.svg_data), spec.svg_size)};
    }
  }
  if (plugin_id == "terminal-tools" || plugin_id == "shell") {
    return {"art_terminal",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M10 11L16.606 17.606C16.6841 17.6841 16.6841 17.8107 16.606 17.8888L10 24.4948" stroke="#679EFE" stroke-width="3.5"/>
<path d="M20.1211 24.4946H26.8685" stroke="#679EFE" stroke-width="3.5"/>
</svg>)svg"};
  }
  if (plugin_id == "runtime-context" || plugin_id == "ralph" || plugin_id == "agent-loop") {
    return {"art_loop",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M18.0486 28.4901C12.0858 28.4901 7.25195 23.6562 7.25195 17.6934C13.2148 17.6934 18.0486 22.5272 18.0486 28.4901Z" fill="#A797FC"/>
<path d="M18.0486 6.89667C12.0858 6.89667 7.25195 11.7305 7.25195 17.6934C13.2148 17.6934 18.0486 12.8595 18.0486 6.89667Z" fill="url(#loop_tl)"/>
<path d="M18.0485 28.4901C24.0114 28.4901 28.8452 23.6562 28.8452 17.6934C22.8824 17.6934 18.0485 22.5272 18.0485 28.4901Z" fill="#4561EE"/>
<path d="M18.0485 6.89667C24.0114 6.89667 28.8452 11.7305 28.8452 17.6934C22.8824 17.6934 18.0485 12.8595 18.0485 6.89667Z" fill="#658EFF"/>
<defs><linearGradient id="loop_tl" x1="16.7911" y1="16.1655" x2="8.9819" y2="8.7429" gradientUnits="userSpaceOnUse"><stop stop-color="#A23AE7"/><stop offset="1" stop-color="#E2E2E2"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "web-search" || plugin_id == "session-search") {
    return {"art_search",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M26.5362 26.9865L22.3813 22.8317" stroke="#658EFF" stroke-width="3"/>
<circle cx="15.7661" cy="16.2159" r="6.2056" stroke="url(#search_ring)" stroke-width="4"/>
<path d="M15.7661 10.0103A6.2056 6.2056 0 0 1 21.9717 16.2159" stroke="#658EFF" stroke-width="4"/>
<defs><linearGradient id="search_ring" x1="7.5605" y1="8.0103" x2="23.9717" y2="24.4215" gradientUnits="userSpaceOnUse"><stop stop-color="#41E1AC"/><stop offset="0.65" stop-color="#658EFF"/><stop offset="1" stop-color="#41E1AC"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "auto-review") {
    return {"art_auto_review",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<g transform="translate(1.5 1.5) scale(0.9166667)">
<path d="M18 6L28.5 9.5V17.2C28.5 23.1 24.08 28.4 18 30C11.92 28.4 7.5 23.1 7.5 17.2V9.5L18 6Z" fill="url(#ar_shield)" fill-opacity="0.85"/>
<path d="M14.2 18L16.84 20.63L22.2 15.27" stroke="#FFFFFF" stroke-width="2.2"/>
</g>
<defs><linearGradient id="ar_shield" x1="18" y1="6" x2="18" y2="30" gradientUnits="userSpaceOnUse"><stop stop-color="#7AC2FF"/><stop offset="1" stop-color="#4A65E8"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "voice-input") {
    return {"art_voice",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M23.7324 8.77148V27.2295L21.2324 27.2285V8.77051L23.7324 8.77148ZM14.6797 10.7715L14.6787 25.2295L12.1787 25.2285L12.1797 10.7705L14.6797 10.7715ZM19.3926 22.4131H16.8926V13.5859H19.3926V22.4131ZM10.0625 20.708H7.5625V15.291H10.0625V20.708ZM28.4375 20.708H25.9375V15.291H28.4375V20.708Z" fill="url(#voice_grad)"/>
<defs><linearGradient id="voice_grad" x1="8.246" y1="16.408" x2="32.561" y2="22.97" gradientUnits="userSpaceOnUse"><stop stop-color="#67C7FE"/><stop offset="1" stop-color="#3F77D8"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "plugin-market") {
    return {"art_market",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M8 9.5C8 8.67157 8.67157 8 9.5 8H15.5C16.3284 8 17 8.67157 17 9.5V15.5C17 16.3284 16.3284 17 15.5 17H9.5C8.67157 17 8 16.3284 8 15.5V9.5ZM19 9.5C19 8.67157 19.6716 8 20.5 8H26.5C27.3284 8 28 8.67157 28 9.5V15.5C28 16.3284 27.3284 17 26.5 17H20.5C19.6716 17 19 16.3284 19 15.5V9.5ZM8 20.5C8 19.6716 8.67157 19 9.5 19H15.5C16.3284 19 17 19.6716 17 20.5V26.5C17 27.3284 16.3284 28 15.5 28H9.5C8.67157 28 8 27.3284 8 26.5V20.5ZM22.25 19H24.75V22.25H28V24.75H24.75V28H22.25V24.75H19V22.25H22.25V19Z" fill="url(#market_grad)"/>
<defs><linearGradient id="market_grad" x1="8.5" y1="10" x2="30" y2="26" gradientUnits="userSpaceOnUse"><stop stop-color="#67C7FE"/><stop offset="1" stop-color="#3F77D8"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "forge" || plugin_id == "worktree") {
    return {"art_forge",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<rect x="7" y="7" width="22" height="22" rx="4" fill="url(#forge_card)" fill-opacity="0.85"/>
<circle cx="13" cy="12.5" r="1.9" stroke="#FFFFFF" stroke-width="1.6"/>
<circle cx="13" cy="23.5" r="1.9" stroke="#FFFFFF" stroke-width="1.6"/>
<circle cx="23" cy="23.5" r="1.9" stroke="#FFFFFF" stroke-width="1.6"/>
<path d="M13 14.4V21.6M23 21.6V16.2C23 14.3 21.7 13 19.8 13H18" stroke="#FFFFFF" stroke-width="1.6"/>
<path d="M20 11L18 13L20 15" stroke="#FFFFFF" stroke-width="1.6"/>
<defs><linearGradient id="forge_card" x1="18" y1="7" x2="18" y2="29" gradientUnits="userSpaceOnUse"><stop stop-color="#69B9FF"/><stop offset="1" stop-color="#324DE2"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "timeline") {
    return {"art_timeline",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M10 10V26" stroke="url(#timeline_grad)" stroke-width="2.5"/>
<g fill="url(#timeline_grad)">
<circle cx="10" cy="10" r="3"/>
<circle cx="10" cy="18" r="3"/>
<circle cx="10" cy="26" r="3"/>
<rect x="16" y="8" width="12" height="4" rx="1.5"/>
<rect x="16" y="16" width="8" height="4" rx="1.5"/>
<rect x="16" y="24" width="12" height="4" rx="1.5"/>
</g>
<defs><linearGradient id="timeline_grad" x1="8" y1="8" x2="28" y2="28" gradientUnits="userSpaceOnUse"><stop stop-color="#67C7FE"/><stop offset="1" stop-color="#4A65E8"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "session-inspector") {
    // 精确沿放大镜内圆 (cx=23, cy=23, r=3.25) 裁去底板与文档块右下角，保证镜片内部清澈不渗入背景与横线
    return {"art_inspector",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M13 7H25A2 2 0 0 1 27 9V21A2 2 0 0 1 26.25 22.95A3.25 3.25 0 0 0 19.75 23H13A2 2 0 0 1 11 21V9A2 2 0 0 1 13 7Z" fill="#7FB7FC" fill-opacity="0.55"/>
<path d="M9 11H22A2 2 0 0 1 24 13V19.91A3.25 3.25 0 0 0 21.75 26H9A2 2 0 0 1 7 24V13A2 2 0 0 1 9 11Z" fill="url(#data_panel)"/>
<path d="M10 15H18M10 18H15" stroke="#FFFFFF" stroke-width="1.5"/>
<path d="M26 26L30 30" stroke="#658EFF" stroke-width="3"/>
<circle cx="23" cy="23" r="4.5" stroke="url(#data_lens)" stroke-width="2.5"/>
<defs>
<linearGradient id="data_panel" x1="9" y1="11" x2="23" y2="26" gradientUnits="userSpaceOnUse"><stop stop-color="#6DB9FB"/><stop offset="1" stop-color="#3650DE"/></linearGradient>
<linearGradient id="data_lens" x1="19" y1="19" x2="27" y2="27" gradientUnits="userSpaceOnUse"><stop stop-color="#45D9E7"/><stop offset="1" stop-color="#67C7FE"/></linearGradient>
</defs>
</svg>)svg"};
  }
  if (plugin_id == "cot-translation") {
    return {"art_cot_trans",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<rect x="7" y="7" width="15" height="16" rx="2" fill="url(#trans_src)" fill-opacity="0.82"/>
<path d="M10.8 18.2L14 11.4L17.2 18.2M12.2 15.5H15.8" stroke="#FFFFFF" stroke-width="1.5"/>
<rect x="16" y="15" width="13" height="14" rx="2" fill="url(#trans_dst)"/>
<path d="M22.5 18.2V20M18.8 20H26.2M24.2 20C23.8 22.8 22 24.6 19.2 25.6M20.6 21.8C22 23.6 23.8 24.8 25.8 25.6" stroke="#FFFFFF" stroke-width="1.4"/>
<defs>
<linearGradient id="trans_src" x1="14.5" y1="7" x2="14.5" y2="23" gradientUnits="userSpaceOnUse"><stop stop-color="#69B9FF"/><stop offset="1" stop-color="#324DE2"/></linearGradient>
<linearGradient id="trans_dst" x1="22.5" y1="15" x2="22.5" y2="29" gradientUnits="userSpaceOnUse"><stop stop-color="#6AECB6"/><stop offset="1" stop-color="#37A6B1"/></linearGradient>
</defs>
</svg>)svg"};
  }
  if (plugin_id == "computer-use" || plugin_id == "browser-use") {
    return {"art_cua",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<g transform="translate(4.036 4.036) scale(1.2201)">
<path d="M9.037 9.69a.498.498 0 0 1 .653-.653l11 4.5a.5.5 0 0 1-.074.949l-4.349 1.041a1 1 0 0 0-.74.739l-1.04 4.35a.5.5 0 0 1-.95.074z" fill="url(#cua_ptr)" stroke="url(#cua_ptr)" stroke-width="2"/>
<path d="M14 4.1 12 6" stroke="#51CFDB" stroke-width="2"/>
<path d="m5.1 8-2.9-.8" stroke="#51CFDB" stroke-width="2"/>
<path d="m6 12-1.9 2" stroke="#51CFDB" stroke-width="2"/>
<path d="M7.2 2.2 8 5.1" stroke="#51CFDB" stroke-width="2"/>
</g>
<defs><linearGradient id="cua_ptr" x1="9" y1="9" x2="21" y2="21" gradientUnits="userSpaceOnUse"><stop stop-color="#86B8F5"/><stop offset="1" stop-color="#5269E1"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "deepseek-chat-import") {
    return {"art_chat_import",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M10 8H26C27.66 8 29 9.34 29 11V21C29 22.66 27.66 24 26 24H15.5L11 28V24H10C8.34 24 7 22.66 7 21V11C7 9.34 8.34 8 10 8Z" fill="url(#import_bubble)" fill-opacity="0.85"/>
<path d="M18 11V18.2M14.8 15L18 18.2L21.2 15" stroke="#FFFFFF" stroke-width="2.2"/>
<path d="M13.5 21H22.5" stroke="#45D9E7" stroke-width="2.2"/>
<defs><linearGradient id="import_bubble" x1="18" y1="8" x2="18" y2="28" gradientUnits="userSpaceOnUse"><stop stop-color="#7AC2FF"/><stop offset="1" stop-color="#4A65E8"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "session-titles") {
    return {"art_session_titles",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<rect x="11.5" y="8" width="17" height="14" rx="2.5" fill="#7CB7FF" fill-opacity="0.55"/>
<path d="M10 12H23C24.3807 12 25.5 13.1193 25.5 14.5V23.5C25.5 24.8807 24.3807 26 23 26H14.5L10.4 30.1C10 30.5 10 30.3 10 29.93V26C8.61929 26 7.5 24.8807 7.5 23.5V14.5C7.5 13.1193 8.61929 12 10 12Z" fill="url(#title_bubble)"/>
<path d="M13 16H20M16.5 16V22" stroke="#FFFFFF" stroke-width="1.6"/>
<defs><linearGradient id="title_bubble" x1="9" y1="12" x2="24" y2="28" gradientUnits="userSpaceOnUse"><stop stop-color="#6FB2EE"/><stop offset="1" stop-color="#3E58D6"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "badge-skill") {
    return {"art_badge",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<rect x="6" y="11.5" width="24" height="13" rx="1.5" fill="url(#badge_bg)"/>
<path d="M10 15V21H11.5C13.2 21 14 20 14 18C14 16 13.2 15 11.5 15H10Z" stroke="#FFFFFF" stroke-width="1.25"/>
<path d="M19.9 15.4C19.2 15 18.7 15 18 15C16.7 15 16 15.6 16 16.5C16 17.5 16.9 17.8 18 18C19.2 18.2 20 18.6 20 19.5C20 20.4 19.2 21 18 21C17.2 21 16.5 20.8 16 20.4" stroke="#FFFFFF" stroke-width="1.25"/>
<path d="M22 15V21M26 15V21M22 18H26" stroke="#FFFFFF" stroke-width="1.25"/>
<defs><linearGradient id="badge_bg" x1="6" y1="11.5" x2="30" y2="24.5" gradientUnits="userSpaceOnUse"><stop stop-color="#658EFF"/><stop offset="1" stop-color="#4D6BFE"/></linearGradient></defs>
</svg>)svg"};
  }
  if (plugin_id == "sidechat") {
    // 严格对齐原版 client-ui-sidechat SidechatGuideArtwork 蓝色对话气泡插画
    return {"art_sidechat",
            R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M12.1154 15.1442H22.5" stroke="#708FF8" stroke-width="2"/>
<path d="M12.1154 19.0385H17.3077" stroke="#708FF8" stroke-width="2"/>
<path d="M7.5646 22.9322C6.2086 20.5832 5.7469 17.8234 6.2644 15.161C6.782 12.4986 8.2439 10.1128 10.3812 8.4428C12.5184 6.7729 15.187 5.9313 17.8955 6.0731C20.6041 6.2148 23.1703 7.3303 25.1216 9.2141C27.073 11.0982 28.278 13.6241 28.5146 16.3264C28.7512 19.0287 28.0033 21.7255 26.4089 23.9201C24.8144 26.1147 22.4808 27.6593 19.8376 28.2693C17.6308 28.7787 15.3324 28.6079 13.2398 27.7963C12.4113 27.4751 11.7162 26.8146 10.8434 26.6474C9.8202 26.4517 8.5713 26.9299 6.9883 28.2693" stroke="#708FF8" stroke-width="2"/>
</svg>)svg"};
  }

  return {"art_default",
          R"svg(<svg viewBox="0 0 36 36" fill="none">
<path d="M24.6294 8.63696C26.2862 8.63705 27.6294 9.98016 27.6294 11.637V12.7825C27.6292 14.4391 26.2861 15.7824 24.6294 15.7825H23.4839C22.6519 15.7825 21.5454 16.3459 21.5454 17.1778V18.1573C21.5454 18.7757 22.216 19.1966 22.8345 19.1965H24.6294C26.2861 19.1965 27.6292 20.5398 27.6294 22.1965V23.9924C27.6292 25.6491 26.2861 26.9924 24.6294 26.9924H22.8345C21.1778 26.9924 19.8347 25.649 19.8345 23.9924V22.1965C19.8345 21.7148 19.4957 21.2327 19.014 21.2327H16.4792C15.7975 21.2327 15.3374 22.0061 15.3374 22.6877V23.8333C15.3373 25.49 13.9942 26.8333 12.3374 26.8333H11.1919C9.53509 26.8333 8.19198 25.49 8.19189 23.8333V22.6877C8.19189 21.0309 9.53504 19.6877 11.1919 19.6877H12.3374C13.1964 19.6877 14.3999 19.0959 14.3999 18.2369V16.0185C14.3999 14.9518 15.2646 14.0872 16.3312 14.0872H19.435C20.0596 14.0872 20.484 13.4071 20.4839 12.7825V11.637C20.4839 9.98011 21.827 8.63696 23.4839 8.63696H24.6294ZM13.4116 11.2468C13.4116 12.6882 12.2431 13.8567 10.8018 13.8567C9.36037 13.8567 8.19189 12.6882 8.19189 11.2468C8.19189 9.80544 9.36037 8.63696 10.8018 8.63696C12.2431 8.63696 13.4116 9.80544 13.4116 11.2468Z" fill="url(#default_grad)"/>
<defs><linearGradient id="default_grad" x1="8.2" y1="8.6" x2="27.6" y2="27" gradientUnits="userSpaceOnUse"><stop stop-color="#67C7FE"/><stop offset="1" stop-color="#4B8BF5"/></linearGradient></defs>
</svg>)svg"};
}

}  // namespace

void renderPluginArtworkGlyph(std::string_view plugin_id, float size) {
  el::ui::PaintBoxProps pb;
  if (plugin_id == "connectors") {
    pb.paint = [](el::Canvas& cv, const el::Rect& r) {
      if (el::ImageRef ref = acquireConnectorsIconBitmap(); ref.valid()) {
        const float side = std::min(r.w, r.h);
        const el::Rect dst{r.x + (r.w - side) * 0.5f, r.y + (r.h - side) * 0.5f, side, side};
        cv.drawImage(ref, dst, el::Rect{}, 1.f);
      }
    };
  } else if (plugin_id == "subagent" || plugin_id == "subagent-codex" ||
             plugin_id == "subagent-claude-code" || plugin_id == "__component_row__") {
    pb.paint = [](el::Canvas& cv, const el::Rect& r) { paintSubagentArtwork(cv, r); };
  } else {
    const auto [key, xml] = resolvePluginArtworkSvg(plugin_id);
    auto art = cachedBuiltinSvg(key, xml);
    pb.paint = [art = std::move(art)](el::Canvas& cv, const el::Rect& r) {
      if (art) art->paint(cv, r, el::Color(0xFF658EFFu));
    };
  }
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

bool renderCustomSvgIcon(std::string_view svg_or_data_uri, float size, el::Color tint) {
  auto custom = tryResolveCustomIconSvg(svg_or_data_uri);
  if (!custom) return false;
  el::ui::PaintBoxProps pb;
  pb.paint = [custom = std::move(custom), tint](el::Canvas& cv, const el::Rect& r) {
    custom->paint(cv, r, tint);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
  return true;
}

void renderPluginArtworkTile(std::string_view plugin_id,
                             std::string_view icon_name,
                             const DshPalette& pal,
                             float box_size,
                             float icon_size,
                             float radius) {
  el::ui::Box(
      el::Mod()
          .fixedWidth(box_size)
          .fixedHeight(box_size)
          .border(pal.border_hairline, 0.5f)
          .radius(radius)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        if (renderCustomSvgIcon(icon_name, icon_size, el::Color(0xFF658EFFu))) {
          return;
        }
        renderPluginArtworkGlyph(plugin_id, icon_size);
      });
}

bool hasConnectorPreviewImage(std::string_view plugin_id) noexcept {
  return findConnectorAssetIndex(plugin_id) >= 0;
}

void renderConnectorPreviewImage(std::string_view plugin_id,
                                 bool english,
                                 const DshPalette& pal,
                                 float max_width) {
  const int asset_index = findConnectorAssetIndex(plugin_id);
  if (asset_index < 0) return;

  constexpr float kPreviewAspectRatio = 300.f / 640.f;
  const float capped_max_w = (max_width > 0.f && std::isfinite(max_width)) ? max_width : 640.f;

  // 外层锁定 maxWidth = min(max_width, container_w) 与 12px 圆角裁剪，避免 2× 1280×600 位图按 96 DPI 撑破布局
  el::Modifier box_mod = el::Mod().fillMaxWidth().background(pal.bg_subtle).radius(12.f).clipContent();
  box_mod.set |= el::kModMaxWidth;
  box_mod.maxWidth = capped_max_w;

  el::ui::Box(box_mod, [asset_index, english, capped_max_w]() {
    el::ui::PaintBoxProps pb;
    pb.measure = [capped_max_w](const el::Constraints& c) -> el::Size {
      const float w = std::clamp(c.availableWidth(capped_max_w), 0.f, capped_max_w);
      return {w, w * kPreviewAspectRatio};
    };
    pb.paint = [asset_index, english](el::Canvas& cv, const el::Rect& r) {
      if (r.w <= 0.f || r.h <= 0.f) return;
      if (el::ImageRef ref = previewCache().acquire(asset_index, english); ref.valid()) {
        cv.drawImage(ref, r, el::Rect{}, 1.f);
      }
    };
    el::ui::PaintBox(pb, el::Mod().fillMaxWidth());
  });
}

void releaseAllConnectorPreviewImages() {
  previewCache().releaseAll();
}

}  // namespace dsh::ui
