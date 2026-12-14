#pragma once

#include "compat/config_store.h"
#include "el/core/shortcut.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

class AppController;

enum class ShortcutGroup : uint8_t {
  Application,
  Input,
  Menus,
  Approval,
};

struct ShortcutCatalogEntry {
  const char* id = "";
  ShortcutGroup group = ShortcutGroup::Application;
  const wchar_t* label_zh = L"";
  const wchar_t* label_en = L"";
  el::KeyChord default_chord{};
  bool editable = true;
  const wchar_t* fixed_keys_zh = nullptr;  // 固定只读条目的展示键位文案
  const wchar_t* fixed_keys_en = nullptr;
};

// 返回全局快捷键目录（对齐原版 ui-shortcuts 核心动作顺序与分组）
const std::vector<ShortcutCatalogEntry>& shortcutCatalog();

// 序列化 / 反序列化 KeyChord（用于持久化至 dsh-native/config.json）
std::string serializeKeyChord(const el::KeyChord& chord);
el::KeyChord parseKeyChord(std::string_view spec);

// 解析指定命令当前生效的快捷键（综合自定义覆盖与默认值）
el::KeyChord resolveShortcutChord(const compat::NativeUiConfig& cfg, std::string_view command_id);

// 将快捷键拆分为独立的按键帽标签列表（如 {"Ctrl", "Alt", "B"}）
std::vector<std::wstring> splitShortcutKeyCaps(const el::KeyChord& chord);

// 格式化命令当前生效快捷键为紧凑串（如 "Ctrl+Alt+B"），供 Tooltip 实时显示
std::wstring formatShortcutDisplay(const compat::NativeUiConfig& cfg, std::string_view command_id);

// 统计当前自定义修改的快捷键数量
size_t countCustomizedShortcuts(const compat::NativeUiConfig& cfg, bool include_sidechat = true);

// 根据当前配置重新向 el::shortcuts() 安装窗口级全部生效绑定
void applyAppShortcutBindings(const std::shared_ptr<AppController>& ctrl);

}  // namespace dsh::ui
