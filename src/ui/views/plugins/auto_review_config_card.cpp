#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"

#include <string>

namespace dsh::ui {
namespace {

// 上游 ReviewSettings：14/20 标签、12/18 说明与 16px 上下留白；公共表单文本助手行高为自动，这里显式指定。
void renderAutoReviewText(std::wstring_view text, float size, float line_h, int weight,
                          el::TokenId color, el::Modifier mod = {}) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.weight = weight;
  f.lineHeight = line_h;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color};
  tp.fontSpec = &f;
  el::ui::Text(tp, std::move(mod));
}

}  // namespace

void renderAutoReviewConfigCard(const std::shared_ptr<AppController>& ctrl,
                                const plugin::PluginRuntimeInfo& p,
                                const DshPalette& pal) {
  (void)pal;
  el::ui::Key(pluginFormKeyHash("custom_card:auto-review"), [&]() {
    const bool safe_calls = pluginCfgBool(p, "safeCalls", true);
    const std::wstring label(ctrl->tr(L"安全调用无需审查", L"Allow safe calls without review"));
    const std::wstring hint(ctrl->tr(
        L"当一次回复中的所有调用都是安全调用时跳过审查，例如读取文件，或编辑工作区写入权限允许的文件。",
        L"Skip the review when every call in a response is safe, such as reading files or editing files that workspace write access allows."));
    // 上游该开关即改即存，没有保存/放弃按钮与覆盖标记
    el::ui::Row(el::Mod().fillMaxWidth().wrapItems(true).alignItems(el::Align::Center)
                    .justifyContent(el::Justify::SpaceBetween).gapSize(24.f).padding(0.f, 16.f),
                [&]() {
      el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
        renderAutoReviewText(label, 14.f, 20.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
        renderAutoReviewText(hint, 12.f, 18.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
      });
      el::ui::Key(pluginFormKeyHash("custom_card:auto-review:switch"), [&]() {
        el::ui::SwitchProps sw;
        sw.checked = safe_calls;
        sw.ariaLabel = label;
        sw.onChange = [ctrl](bool next) {
          ctrl->savePluginConfig("auto-review", nlohmann::json{{"safeCalls", next}});
        };
        el::ui::Switch(sw);
      });
    });
  });
}

}  // namespace dsh::ui
