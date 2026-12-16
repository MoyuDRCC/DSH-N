#pragma once

#include "ui/views/plugins/plugins_views.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

// 稳定 64 位 FNV-1a 哈希，用于为插件配置表单节点生成局部隔离 Key
constexpr uint64_t pluginFormKeyHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string trimAsciiCopy(std::string_view sv);
std::wstring trimWideCopy(std::wstring_view sv);
bool parseStrictInt64(std::wstring_view raw, int64_t& out) noexcept;

// 读取插件当前生效配置与用户覆盖状态
bool isPluginFieldOverridden(const plugin::PluginRuntimeInfo& p, std::string_view key);
std::string pluginCfgStr(const plugin::PluginRuntimeInfo& p, const char* key, std::string_view def = {});
int64_t pluginCfgInt(const plugin::PluginRuntimeInfo& p, const char* key, int64_t def);
bool pluginCfgBool(const plugin::PluginRuntimeInfo& p, const char* key, bool def);
std::vector<std::string> readPluginJsonStringArray(const nlohmann::json& obj, const char* key);

// 判断是否为常驻「内置插件配置」页（内置配置表单底部统一仅展示单「保存」按钮）
bool isBuiltinPluginConfigView(const plugin::PluginRuntimeInfo& p) noexcept;

// 绑定草稿字段更新，同时清除该字段的暂存「恢复默认」标记
template <typename D, typename M>
auto bindStagedField(el::State<D> st, M D::*member, std::string key) {
  return [st, member, k = std::move(key)](M v) mutable {
    auto d = st.peek();
    d.*member = std::move(v);
    if (!k.empty()) d.reset_keys.erase(k);
    st.set(std::move(d));
  };
}

// 校验暂存整数输入：已标记「恢复默认」或留空时延迟在点击「保存」时写入 nullptr
bool evaluateStagedIntField(std::wstring_view raw_w,
                            int64_t min_v,
                            int64_t max_v,
                            bool has_max,
                            const plugin::PluginRuntimeInfo& p,
                            const char* key,
                            int64_t eff_val,
                            const std::unordered_set<std::string>& reset_keys,
                            bool& dirty,
                            nlohmann::json& patch);

// 公共文本、提示语、说明横幅与「已覆盖 + 恢复默认」角标原语
void renderPluginFormText(std::wstring_view text,
                          float size,
                          int weight,
                          el::TokenId color_tok,
                          el::Modifier mod = {},
                          bool mono = false,
                          bool single_line = false,
                          bool selectable = false);

void renderFieldHint(std::wstring_view text, bool danger = false);

void renderNoticeBanner(const DshPalette& pal, std::wstring_view text, bool warn_icon = false);

void renderFieldResetBadge(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           std::string_view key,
                           const std::function<void(std::string_view)>& on_reset);

// 暂存式插件表单上下文：按字段 Key 隔离状态，「恢复默认」仅更新草稿并标脏，点击「保存」统一提交
struct PluginFormCtx {
  const std::shared_ptr<AppController>& ctrl;
  const plugin::PluginRuntimeInfo& p;
  const DshPalette& pal;
  const std::unordered_set<std::string>* reset_keys = nullptr;
  std::function<void(std::string_view)> on_reset;

  bool isOverriddenDraft(std::string_view key) const;
  void divider() const;
  void subPanel(float gap, el::Slot body) const;

  void headRow(std::string_view key,
               std::wstring_view label,
               std::wstring_view help_tip = {},
               std::wstring_view badge = {},
               PluginTagTone badge_tone = PluginTagTone::Neutral) const;

  void input(std::string_view key,
             std::wstring_view label,
             const std::wstring& val,
             std::wstring_view ph,
             bool invalid,
             std::wstring_view hint,
             std::function<void(std::wstring)> on_change,
             std::wstring_view help_tip = {},
             bool password = false,
             std::wstring_view badge = {},
             PluginTagTone badge_tone = PluginTagTone::Neutral) const;

  void select(std::string_view key,
              std::wstring_view label,
              const std::vector<el::ui::SelectOption>& opts,
              std::string_view cur_u8,
              std::wstring_view hint,
              std::function<void(std::string)> on_change,
              bool warn_hint = false,
              bool disabled = false) const;

  void toggle(std::string_view key,
              std::wstring_view label,
              std::wstring_view desc,
              bool checked,
              std::function<void(bool)> on_change) const;

  // 渲染表单外框与底栏：内置插件配置页强制仅显示单「保存」按钮；普通插件按需展示「放弃更改」
  void frame(bool dirty,
             bool valid,
             std::function<void()> on_save,
             el::Slot body,
             std::function<void()> on_discard = {}) const;
};

}  // namespace dsh::ui
