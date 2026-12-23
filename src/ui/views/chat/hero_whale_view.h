#pragma once

#include "el/ui.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

class AppController;

// 新会话背景鲸鱼跃水动画句柄（点击空白处交替播放点阵 / 代码两种 137 帧跃水动画，静默期零 CPU）
struct HeroWhaleController {
  bool playing = false;
  bool next_is_code = false;  // 首次播放点阵模式，下次交替为代码填充模式（对齐原版 PixelWhale）
  double start_ms = 0.0;

  void triggerPlay();
};

// 渲染新会话底层鲸鱼跃水动画画布（对齐原版 PixelWhale + breach-atlas.webp）
void renderHeroBreachWhale(const std::shared_ptr<HeroWhaleController>& ctrl,
                           const DshPalette& pal,
                           bool dark);

// 渲染 34px 标题鲸鱼标识（含原版 HeroShell.module.css 悬停 1.6s 轻游摆动微动效）
void renderHeroSwimmingWhaleLogo(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 float width_px,
                                 el::Color color);

// 渲染运行态深潜游动小鲸鱼（对齐原版 RunningWhaleTail，纯绘制期 1.6s 柔和摆动，零布局重排）
void renderAnimatedRunningWhale(float size_px, el::Color color);

}  // namespace dsh::ui
