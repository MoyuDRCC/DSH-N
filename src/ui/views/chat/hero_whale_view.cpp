#include "ui/views/chat/hero_whale_view.h"

#include "compat/zstd_frames.h"
#include "el/core/animation.h"
#include "el/gfx/svg_doc.h"
#include "ui/theme/dsh_icons.h"
#include "ui/state/app_controller.h"
#include "ui/theme/motion_primitives.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace dsh::ui {

extern const uint8_t kWhaleBreachAtlasZst[];
extern const size_t kWhaleBreachAtlasZstSize;

namespace {

constexpr int kAtlasW = 192;
constexpr int kAtlasH = 108;
constexpr int kAtlasFrames = 137;
constexpr double kRippleDurationMs = 5700.0;
constexpr double kFrameIntervalMs = 1000.0 / 24.0;
constexpr float kActiveOpacity = 0.65f;

struct WhaleCell {
  uint8_t x;
  uint8_t y;
  uint8_t r;  // 点阵半径归一化值 [0..255]
  uint8_t g;  // 不透明度归一化值 [0..255]
};

struct WhaleAtlasData {
  bool ready = false;
  std::vector<WhaleCell> cells;
  std::array<uint32_t, kAtlasFrames + 1> offsets{};
};

// 懒加载并解压内嵌的 137 帧原版 breach-atlas 数据（仅在首次播放时解压一次，约 1.25MB）
const WhaleAtlasData& ensureWhaleAtlas() {
  static WhaleAtlasData data = []() {
    WhaleAtlasData out;
    auto decoded = dsh::compat::decompressFirstZstdFrame(
        std::span<const uint8_t>(kWhaleBreachAtlasZst, kWhaleBreachAtlasZstSize));
    if (!decoded.ok()) return out;
    const auto& raw = decoded.value();
    const size_t header_bytes = 6 + static_cast<size_t>(kAtlasFrames) * 4;
    if (raw.size() < header_bytes) return out;

    const auto* ptr = reinterpret_cast<const uint8_t*>(raw.data());
    uint16_t w = 0, h = 0, frames = 0;
    std::memcpy(&w, ptr, 2);
    std::memcpy(&h, ptr + 2, 2);
    std::memcpy(&frames, ptr + 4, 2);
    if (w != kAtlasW || h != kAtlasH || frames != kAtlasFrames) return out;

    uint32_t total = 0;
    out.offsets[0] = 0;
    for (int i = 0; i < kAtlasFrames; ++i) {
      uint32_t c = 0;
      std::memcpy(&c, ptr + 6 + static_cast<size_t>(i) * 4, 4);
      total += c;
      out.offsets[static_cast<size_t>(i) + 1] = total;
    }
    if (raw.size() < header_bytes + static_cast<size_t>(total) * 4) return out;

    const uint8_t* xs = ptr + header_bytes;
    const uint8_t* ys = xs + total;
    const uint8_t* rs = ys + total;
    const uint8_t* gs = rs + total;
    out.cells.resize(total);
    for (uint32_t i = 0; i < total; ++i) {
      out.cells[i] = {xs[i], ys[i], rs[i], gs[i]};
    }
    out.ready = true;
    return out;
  }();
  return data;
}

// 代码填充模式缓存：按原版 code-fill.ts 16 条语句与确定性 LCG (0x9e3779b9) 分块预排版
struct CodeSlice {
  std::wstring text;
  float x = 0.f;
  float y = 0.f;
  float w = 0.f;
  float alpha = 1.f;
  uint8_t cx = 0;
  uint8_t cy = 0;
};

struct CodeGridCache {
  int quant_w = 0;
  el::FontSpec font{};
  std::vector<CodeSlice> slices;
};

const CodeGridCache& ensureCodeGrid(float scene_w, float scene_h) {
  static CodeGridCache cache;
  const int qw = std::max(1, static_cast<int>(std::round(scene_w / 16.f)) * 16);
  if (cache.quant_w == qw && !cache.slices.empty()) return cache;

  cache.quant_w = qw;
  cache.slices.clear();

  static constexpr const wchar_t* kPhrases[] = {
      L"// Everything is a plugin",   L"ctx.plugin(Agent)",        L"await agent.run()",
      L"ctx.on(\"turn/end\", next)",  L"const tools = ctx.tools",  L"await session.append(event)",
      L"return next()",               L"ctx.effect(() => dispose)", L"const { skills } = ctx",
      L"yield tool.result",           L"type Context = Harness",   L"MCP.connect()",
      L"useSession()",                L"const workspace = cwd",    L"await runtime.start()",
      L"// Creator Mode",
  };
  constexpr size_t kPhraseCount = std::size(kPhrases);

  cache.font = el::Tok::font(el::Tk::kFontMono);
  cache.font.size = 7.f;
  cache.font.lineHeight = 8.4f;
  cache.font.weight = 500;
  const float char_w = cache.font.size * 0.6f;
  const float cell = scene_w / static_cast<float>(kAtlasW);
  const float line_step = cache.font.size * 1.2f;

  uint32_t seed = 0x9e3779b9u;
  auto nextRand = [&]() -> float {
    seed = seed * 1664525u + 1013904223u;
    return static_cast<float>(seed) / 4294967296.f;
  };

  // 逐字符采样并按同图集格 (cx, cy) 合并相邻非空字符：保持逐字轮廓精度同时跳过空白并减半每帧绘制调用
  for (float y = cache.font.size; y < scene_h; y += line_step) {
    const int cy = std::clamp(static_cast<int>(y / cell), 0, kAtlasH - 1);
    for (float x = -nextRand() * cache.font.size * 10.f; x < scene_w;) {
      const std::wstring_view phrase = kPhrases[static_cast<size_t>(nextRand() * kPhraseCount) % kPhraseCount];
      const float word_alpha = 0.65f + nextRand() * 0.35f;
      const float room = static_cast<float>(phrase.size()) * char_w;
      size_t pos = 0;
      while (pos < phrase.size()) {
        if (phrase[pos] == L' ') {
          ++pos;
          continue;
        }
        const float sx0 = x + static_cast<float>(pos) * char_w;
        const int cx0 = std::clamp(static_cast<int>((sx0 + char_w * 0.5f) / cell), 0, kAtlasW - 1);
        size_t end = pos + 1;
        while (end < phrase.size() && phrase[end] != L' ') {
          const float sx_next = x + static_cast<float>(end) * char_w;
          const int cx_next = std::clamp(static_cast<int>((sx_next + char_w * 0.5f) / cell), 0, kAtlasW - 1);
          if (cx_next != cx0) break;
          ++end;
        }
        const float sw = static_cast<float>(end - pos) * char_w;
        if (sx0 + sw >= 0.f && sx0 <= scene_w) {
          cache.slices.push_back(CodeSlice{
              std::wstring(phrase.substr(pos, end - pos)),
              sx0, y, sw, word_alpha,
              static_cast<uint8_t>(cx0), static_cast<uint8_t>(cy),
          });
        }
        pos = end;
      }
      x += room + cache.font.size * (0.35f + nextRand() * 0.65f);
    }
  }
  return cache;
}

}  // namespace

void HeroWhaleController::triggerPlay() {
  if (playing || el::isReducedMotion()) return;
  playing = true;
  start_ms = el::animationNowMs();
  el::requestRedraw();
}

void renderHeroBreachWhale(const std::shared_ptr<HeroWhaleController>& ctrl,
                           const DshPalette& pal,
                           bool dark) {
  (void)pal;
  el::ui::Key(0x48574252ULL, [&]() {
    auto tick = usePaintTick();
    el::ui::PaintBoxProps pb;
    pb.measure = [](const el::Constraints& c) -> el::Size {
      return {
          std::isfinite(c.maxW) ? c.maxW : 0.f,
          std::isfinite(c.maxH) ? c.maxH : 0.f,
      };
    };
    pb.paint = [ctrl, dark, tick](el::Canvas& cv, const el::Rect& r) {
    if (!ctrl->playing || r.w <= 0.f || r.h <= 0.f) return;

    const double now = el::animationNowMs();
    const double progress = (now - ctrl->start_ms) / kRippleDurationMs;
    if (progress >= 1.0) {
      ctrl->playing = false;
      ctrl->next_is_code = !ctrl->next_is_code;
      return;
    }

    const auto& atlas = ensureWhaleAtlas();
    if (!atlas.ready) {
      ctrl->playing = false;
      return;
    }

    // 24 FPS 局部脏区预约下一帧（仅重绘跃水鲸鱼舞台矩形，避免整窗重绘）
    schedulePaintTick(tick, r, 0.f, kFrameIntervalMs / 1000.0);

    const int frame = std::clamp(static_cast<int>(progress * kAtlasFrames), 0, kAtlasFrames - 1);
    const float fade = static_cast<float>(std::clamp(std::min({1.0, progress * 15.0, (1.0 - progress) * 10.0}), 0.0, 1.0));
    if (fade <= 0.002f) return;

    // 严格对齐原版 renderer.ts 舞台尺寸与中心定位
    const float scene_w = std::min({std::max(r.w * 0.94f, 720.f), r.h * 1.6f, 1120.f}) * 1.12f;
    const float scene_h = scene_w * static_cast<float>(kAtlasH) / static_cast<float>(kAtlasW);
    const float left = r.x + (r.w - scene_w) * 0.5f;
    const float top = r.y + r.h * 0.43f - scene_h * 0.5f;
    const float cell = scene_w / static_cast<float>(kAtlasW);
    // 对齐原版 PixelWhale 克制灰度与 0.18 * 0.52 不透明度，避免干扰前景文字阅读
    const float canvas_opacity = 0.18f;

    const uint32_t begin = atlas.offsets[static_cast<size_t>(frame)];
    const uint32_t end = atlas.offsets[static_cast<size_t>(frame) + 1];

    if (!ctrl->next_is_code) {
      const el::Color dot_col = dark ? el::Color(0xFFF1F3F6u) : el::Color(0xFF111317u);
      const float gain = 0.65f * 0.8f * canvas_opacity * fade;
      for (uint32_t i = begin; i < end; ++i) {
        const WhaleCell& c = atlas.cells[i];
        const float raw_a = (static_cast<float>(c.g) / 255.f) * gain;
        const float a = std::round(raw_a * 32.f) / 32.f;
        if (a <= 0.004f) continue;
        const float rad = (static_cast<float>(c.r) / 255.f) * cell;
        if (rad < 0.35f) continue;
        const float cx = left + (static_cast<float>(c.x) + 0.5f) * cell;
        const float cy = top + (static_cast<float>(c.y) + 0.5f) * cell;
        cv.fillEllipse({cx - rad, cy - rad, rad * 2.f, rad * 2.f}, dot_col.withAlpha(a));
      }
      return;
    }

    // 模式 2：中性灰度代码填充跃水（code）
    static thread_local std::array<uint8_t, kAtlasW * kAtlasH> mask;
    mask.fill(0);
    for (uint32_t i = begin; i < end; ++i) {
      const WhaleCell& c = atlas.cells[i];
      mask[static_cast<size_t>(c.y) * kAtlasW + c.x] = c.g;
    }

    const auto& grid = ensureCodeGrid(scene_w, scene_h);
    const el::Color base = dark ? el::Color(0xFFE5E7EBu) : el::Color(0xFF1F2329u);
    const float level = std::min(1.f, 0.65f * 1.5f) * canvas_opacity * fade;
    for (const auto& s : grid.slices) {
      const uint8_t g = mask[static_cast<size_t>(s.cy) * kAtlasW + s.cx];
      if (g < 4) continue;
      const float a = (static_cast<float>(g) / 255.f) * s.alpha * level;
      if (a <= 0.004f) continue;
      el::paintText(cv, s.text, grid.font,
                    {left + s.x, top + s.y - grid.font.lineHeight * 0.5f, s.w + 8.f, grid.font.lineHeight},
                    base.withAlpha(a), el::Align::Start, false, false);
    }
  };
    el::ui::PaintBox(pb, el::Mod().fillMaxSize());
  });
}

void renderHeroSwimmingWhaleLogo(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 float width_px,
                                 el::Color color) {
  // 对齐原版 HeroShell.module.css hero-fish-swim：纯绘制期推进，零 compose/layout 开销
  struct SwimState {
    bool hovering = false;
    double start_ms = 0.0;
    double last_ms = 0.0;
    float angle = 0.f;
    float dx = 0.f;
    float dy = 0.f;
  };
  auto st = el::ui::UseMemo<std::shared_ptr<SwimState>>(1u, []() { return std::make_shared<SwimState>(); });

  el::ui::Column(el::Mod().alignItems(el::Align::Center), [&]() {
  el::ui::Box(
      el::Mod().fixedWidth(width_px).fixedHeight(width_px),
      [st](el::Event& ev) {
        if (ev.type == el::EventType::PointerEnter) {
          if (!st->hovering) {
            st->hovering = true;
            st->start_ms = el::animationNowMs();
            st->last_ms = st->start_ms;
            el::requestPaintFrame();
          }
          return false;
        }
        if (ev.type == el::EventType::PointerLeave) {
          if (st->hovering) {
            st->hovering = false;
            st->last_ms = el::animationNowMs();
            el::requestPaintFrame();
          }
          return false;
        }
        return false;
      },
      [&]() {
        el::ui::PaintBoxProps pb;
        pb.paint = [st, color](el::Canvas& cv, const el::Rect& r) {
          const double now = el::animationNowMs();
          bool keep_anim = false;
          if (st->hovering && !el::isReducedMotion()) {
            const float p = static_cast<float>(std::fmod(std::max(0.0, now - st->start_ms), 1600.0) / 1600.0);
            auto easeInOut = [](float t) { return t * t * (3.f - 2.f * t); };
            if (p < 0.35f) {
              const float k = easeInOut(p / 0.35f);
              st->angle = -4.0f * k;
              st->dx = -0.4f * k;
              st->dy = -0.9f * k;
            } else if (p < 0.70f) {
              const float k = easeInOut((p - 0.35f) / 0.35f);
              st->angle = -4.0f + 5.6f * k;
              st->dx = -0.4f + 0.7f * k;
              st->dy = -0.9f + 1.1f * k;
            } else {
              const float k = easeInOut((p - 0.70f) / 0.30f);
              st->angle = 1.6f * (1.f - k);
              st->dx = 0.3f * (1.f - k);
              st->dy = 0.2f * (1.f - k);
            }
            keep_anim = true;
          } else if (std::abs(st->angle) > 0.05f || std::abs(st->dy) > 0.05f || std::abs(st->dx) > 0.05f) {
            const float dt = static_cast<float>(std::clamp((now - st->last_ms) / 16.6667, 0.2, 4.0));
            const float decay = std::pow(0.72f, dt);
            st->angle *= decay;
            st->dx *= decay;
            st->dy *= decay;
            keep_anim = true;
          } else {
            st->angle = 0.f;
            st->dx = 0.f;
            st->dy = 0.f;
          }
          st->last_ms = now;

          const el::Point pivot{r.x + r.w * 0.5f, r.y + r.h * 0.6f};
          el::Mat3x2 xf = el::Mat3x2::rotateAbout(st->angle, pivot);
          xf.dx += st->dx;
          xf.dy += st->dy;
          cv.pushTransform(xf);
          paintWhaleLogo(cv, r, color);
          cv.popTransform();
          if (keep_anim) el::requestPaintFrame();
        };
        el::ui::PaintBox(pb, el::Mod().fillMaxSize());
      });
    // React 座位：conversation.hero.brand.mark（Hero 品牌鲸鱼标记）
    ctrl->uiPluginHost().renderSeat(pal, "conversation.hero.brand.mark", 34.f);
  });
}

void renderAnimatedRunningWhale(float size_px, el::Color color) {
  // 对齐原版 RunningWhaleTail.tsx：随主题深潜蓝着色的描边镂空鲸尾矢量图标（纯绘制期推进，零 compose/layout）
  static constexpr std::string_view kWhaleTailSvg =
      R"(<svg viewBox="0 0 16 16" fill="none">)"
      R"(<path stroke="currentColor" stroke-width="1" stroke-linecap="round" stroke-linejoin="round" d="M8.844 13.742C8.967 12.328 8.45 10.4 8.45 9.65C8.45 8.94 8.88 8.43 9.6 8.43C11.285 8.43 12.106 8.281 12.685 8.104C13.71 7.791 14.585 6.768 15.055 5.945C15.137 5.803 14.99 5.641 14.829 5.671C13.829 5.86 12.828 5.376 11.827 4.978C10.659 4.514 9.491 4.707 8.935 4.876C8.805 4.915 8.658 4.819 8.636 4.686C8.468 3.643 7.405 2.615 5.498 2.238C4.54 2.048 3.748 1.574 3.347 1.202C3.252 1.113 3.088 1.125 3.03 1.242C2.628 2.059 2.168 3.82 5.248 6.115C5.82 6.494 6.31 6.785 6.574 7.637C6.72 8.104 6.157 9.168 6.061 9.368C5.157 11.27 5.089 12.19 4.926 13.742"/>)"
      R"(</svg>)";
  el::ui::Key(0x48575255ULL, [&]() {
    auto tick = usePaintTick();
    el::ui::PaintBoxProps pb;
    pb.paint = [color, tick](el::Canvas& cv, const el::Rect& r) {
      static el::SvgDocument s_tail;
      static bool s_parsed = false;
      if (!s_parsed) {
        s_parsed = true;
        el::SvgDocument::parse(kWhaleTailSvg, &s_tail);
      }
      if (el::isReducedMotion()) {
        s_tail.paint(cv, r, color, true);
        return;
      }
      const float p = static_cast<float>(std::fmod(el::animationNowMs(), 1600.0) / 1600.0);
      const float rad = p * 6.2831853f;
      const float angle = -6.0f * std::sin(rad) + 1.8f * std::sin(rad * 2.f);
      const float dy = -1.2f * std::sin(rad);
      const el::Point pivot{r.x + r.w * 0.5f, r.y + r.h * 0.72f};
      el::Mat3x2 xf = el::Mat3x2::rotateAbout(angle, pivot);
      xf.dy += dy;
      cv.pushTransform(xf);
      s_tail.paint(cv, r, color, true);
      cv.popTransform();
      schedulePaintTick(tick, r, 3.f, 1.0 / 30.0);
    };
    el::ui::PaintBox(pb, el::Mod().fixedWidth(size_px).fixedHeight(size_px));
  });
}

}  // namespace dsh::ui
