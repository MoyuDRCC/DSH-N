#include "ui/views/plugins/connector_preview_image.h"

#include "el/gfx/image.h"
#include "el/ui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <vector>

namespace dsh::ui {

#define DSH_DECL_ASSET(name) extern const uint8_t name[]; extern const size_t name##Size
#define DSH_DECL_PREVIEW(stem) \
  DSH_DECL_ASSET(kConnPreview##stem##Png); \
  DSH_DECL_ASSET(kConnPreview##stem##ZhPng)
#define DSH_DECL_PLUGIN_PREVIEW(stem) \
  DSH_DECL_ASSET(kPluginPreview##stem##Png); \
  DSH_DECL_ASSET(kPluginPreview##stem##ZhPng)

// 由 src/ui/CMakeLists.txt 经 EmbedBinary.cmake 嵌入的 2× 双语功能预览图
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

// 插件 2× 预览资源静态表（零拷贝引用只读段字节，规避 SIOF）
struct PreviewAssetSpec {
  std::string_view plugin_id;
  const uint8_t* preview_en;
  size_t preview_en_size;
  const uint8_t* preview_zh;
  size_t preview_zh_size;
};

const std::array<PreviewAssetSpec, 21>& previewAssetTable() noexcept {
  static const std::array<PreviewAssetSpec, 21> kTable = {{
      {"connectors", kConnPreviewConnectorsPng, kConnPreviewConnectorsPngSize,
       kConnPreviewConnectorsZhPng, kConnPreviewConnectorsZhPngSize},
      {"feishu", kConnPreviewFeishuPng, kConnPreviewFeishuPngSize,
       kConnPreviewFeishuZhPng, kConnPreviewFeishuZhPngSize},
      {"wecom", kConnPreviewWecomPng, kConnPreviewWecomPngSize,
       kConnPreviewWecomZhPng, kConnPreviewWecomZhPngSize},
      {"dingtalk", kConnPreviewDingtalkPng, kConnPreviewDingtalkPngSize,
       kConnPreviewDingtalkZhPng, kConnPreviewDingtalkZhPngSize},
      {"tencent-meeting", kConnPreviewTencentMeetingPng, kConnPreviewTencentMeetingPngSize,
       kConnPreviewTencentMeetingZhPng, kConnPreviewTencentMeetingZhPngSize},
      {"notion", kConnPreviewNotionPng, kConnPreviewNotionPngSize,
       kConnPreviewNotionZhPng, kConnPreviewNotionZhPngSize},
      {"tencent-docs", kConnPreviewTencentDocsPng, kConnPreviewTencentDocsPngSize,
       kConnPreviewTencentDocsZhPng, kConnPreviewTencentDocsZhPngSize},
      {"linear", kConnPreviewLinearPng, kConnPreviewLinearPngSize,
       kConnPreviewLinearZhPng, kConnPreviewLinearZhPngSize},
      {"computer-use", kPluginPreviewComputerUsePng, kPluginPreviewComputerUsePngSize,
       kPluginPreviewComputerUseZhPng, kPluginPreviewComputerUseZhPngSize},
      {"auto-review", kPluginPreviewAutoReviewPng, kPluginPreviewAutoReviewPngSize,
       kPluginPreviewAutoReviewZhPng, kPluginPreviewAutoReviewZhPngSize},
      {"badge-skill", kPluginPreviewBadgeSkillPng, kPluginPreviewBadgeSkillPngSize,
       kPluginPreviewBadgeSkillZhPng, kPluginPreviewBadgeSkillZhPngSize},
      {"cot-translation", kPluginPreviewCotTranslationPng, kPluginPreviewCotTranslationPngSize,
       kPluginPreviewCotTranslationZhPng, kPluginPreviewCotTranslationZhPngSize},
      {"forge", kPluginPreviewForgePng, kPluginPreviewForgePngSize,
       kPluginPreviewForgeZhPng, kPluginPreviewForgeZhPngSize},
      {"plugin-market", kPluginPreviewPluginMarketPng, kPluginPreviewPluginMarketPngSize,
       kPluginPreviewPluginMarketZhPng, kPluginPreviewPluginMarketZhPngSize},
      {"session-auto-resume", kPluginPreviewSessionAutoResumePng, kPluginPreviewSessionAutoResumePngSize,
       kPluginPreviewSessionAutoResumeZhPng, kPluginPreviewSessionAutoResumeZhPngSize},
      {"session-inspector", kPluginPreviewSessionInspectorPng, kPluginPreviewSessionInspectorPngSize,
       kPluginPreviewSessionInspectorZhPng, kPluginPreviewSessionInspectorZhPngSize},
      {"session-search", kPluginPreviewSessionSearchPng, kPluginPreviewSessionSearchPngSize,
       kPluginPreviewSessionSearchZhPng, kPluginPreviewSessionSearchZhPngSize},
      {"session-titles", kPluginPreviewSessionTitlesPng, kPluginPreviewSessionTitlesPngSize,
       kPluginPreviewSessionTitlesZhPng, kPluginPreviewSessionTitlesZhPngSize},
      {"terminal-tools", kPluginPreviewTerminalToolsPng, kPluginPreviewTerminalToolsPngSize,
       kPluginPreviewTerminalToolsZhPng, kPluginPreviewTerminalToolsZhPngSize},
      {"timeline", kPluginPreviewTimelinePng, kPluginPreviewTimelinePngSize,
       kPluginPreviewTimelineZhPng, kPluginPreviewTimelineZhPngSize},
      {"voice-input", kPluginPreviewVoiceInputPng, kPluginPreviewVoiceInputPngSize,
       kPluginPreviewVoiceInputZhPng, kPluginPreviewVoiceInputZhPngSize},
  }};
  return kTable;
}

int findPreviewAssetIndex(std::string_view plugin_id) noexcept {
  const auto& table = previewAssetTable();
  for (size_t i = 0; i < table.size(); ++i) {
    if (table[i].plugin_id == plugin_id) return static_cast<int>(i);
  }
  return -1;
}

// 2× 预览图严格 2 槽 LRU 缓存：单张 1280×720 RGBA ≈ 3.52 MiB，峰值 <= 7.03 MiB，保护 ImageStore 32 MiB 预算
class ConnectorPreviewCache {
 public:
  static constexpr size_t kMaxSlots = 2;

  el::ImageRef acquire(int asset_index, bool english, float& src_w, float& src_h) {
    const auto& table = previewAssetTable();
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
        src_w = slots_[i].handle.width;
        src_h = slots_[i].handle.height;
        if (i != 0) {
          std::rotate(slots_.begin(), slots_.begin() + static_cast<std::ptrdiff_t>(i),
                      slots_.begin() + static_cast<std::ptrdiff_t>(i + 1));
        }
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

    const PreviewAssetSpec& spec = table[static_cast<size_t>(asset_index)];
    const uint8_t* png_data = english ? spec.preview_en : spec.preview_zh;
    const size_t png_size = english ? spec.preview_en_size : spec.preview_zh_size;
    if (!png_data || png_size == 0) return {};

    el::ImageHandle handle = store->create(png_data, png_size);
    if (!handle.valid()) return {};
    src_w = handle.width;
    src_h = handle.height;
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

}  // namespace

bool hasConnectorPreviewImage(std::string_view plugin_id) noexcept {
  return findPreviewAssetIndex(plugin_id) >= 0;
}

void renderConnectorPreviewImage(std::string_view plugin_id,
                                 bool english,
                                 const DshPalette& pal,
                                 float max_width) {
  const int asset_index = findPreviewAssetIndex(plugin_id);
  if (asset_index < 0) return;

  constexpr float kPreviewAspectRatio = 9.f / 16.f;
  // 非正数表示不设上限、铺满容器宽度；正数保留旧的最大宽度上限
  const bool has_max_w = max_width > 0.f && std::isfinite(max_width);
  const float capped_max_w = has_max_w ? max_width : 0.f;

  // 16:9 容器按需锁定 maxWidth，按原图比例 contain 绘制（其它插件 1280×600 预览留边不裁切）
  el::Modifier box_mod = el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 0.5f)
                             .radius(14.f).clipContent();
  if (has_max_w) {
    box_mod.set |= el::kModMaxWidth;
    box_mod.maxWidth = capped_max_w;
  }

  el::ui::Box(box_mod, [asset_index, english, capped_max_w, has_max_w]() {
    el::ui::PaintBoxProps pb;
    pb.measure = [capped_max_w, has_max_w](const el::Constraints& c) -> el::Size {
      const float w = has_max_w ? std::clamp(c.availableWidth(capped_max_w), 0.f, capped_max_w) : c.availableWidth(960.f);
      return {w, w * kPreviewAspectRatio};
    };
    pb.paint = [asset_index, english](el::Canvas& cv, const el::Rect& r) {
      if (r.w <= 0.f || r.h <= 0.f) return;
      float src_w = 0.f;
      float src_h = 0.f;
      el::ImageRef ref = previewCache().acquire(asset_index, english, src_w, src_h);
      if (!ref.valid() || src_w <= 0.f || src_h <= 0.f) return;
      const float fit = std::min(r.w / src_w, r.h / src_h);
      const float draw_w = src_w * fit;
      const float draw_h = src_h * fit;
      const el::Rect dst{r.x + (r.w - draw_w) * 0.5f, r.y + (r.h - draw_h) * 0.5f, draw_w, draw_h};
      cv.drawImage(ref, dst, {0.f, 0.f, src_w, src_h}, 1.f);
    };
    el::ui::PaintBox(pb, el::Mod().fillMaxWidth());
  });
}

void releaseAllConnectorPreviewImages() {
  previewCache().releaseAll();
}

}  // namespace dsh::ui
