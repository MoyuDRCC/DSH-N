#pragma once

#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// 按会话隔离的轻量输入框绑定（供主区与右侧 Dock 嵌入式会话共享无状态输入子组件，彻底零串台）
struct ComposerBinding {
  std::string target_session_id;  // 空串表示主区新建草稿，非空表示绑定的目标会话 ID
  bool is_main_composer = false;
  bool readonly = false;
  bool is_hero = false;

  std::function<std::wstring()> get_draft;
  std::function<void(std::wstring)> set_draft;
  std::function<std::vector<std::wstring>()> get_attachments;
  std::function<void(size_t)> remove_attachment;
  std::function<void()> pick_attachments;
  std::function<void(const std::vector<std::wstring>&)> add_dropped_files;
  std::function<bool(const std::vector<std::wstring>&)> handle_paste_files;
  std::function<bool(const el::ClipboardImage&)> handle_paste_image;
  std::function<bool(size_t, size_t)> consume_range;
  std::function<int()> get_caret_pos;
  std::function<void(int)> set_caret_pos;
  // 返回 true 表示已由绑定层消费本次 "/" 下拉命令点选，false 交由 Mention 默认插入文本
  std::function<bool(const el::ui::MentionItem&, size_t trig_pos, size_t query_end)> on_pick_slash_command;
  std::function<void(bool use_complementary)> on_submit;
};

// 按光标前文本 draft[0..caret] 判定 leading_only，构建 "+" 面板斜杠命令菜单候选
std::vector<el::ui::MentionItem> buildComposerAddMenuItems(
    const std::shared_ptr<AppController>& ctrl,
    const ComposerBinding& binding);

// 共享无状态待发送附件横向滚动轨（图片缩略图灯箱预览 + 文件卡片 + 悬停删除钮）
void renderComposerAttachmentRail(const DshPalette& pal,
                                  const ComposerBinding& binding,
                                  float avail_width,
                                  el::State<std::wstring> lightbox_path);

// 统一处理 "/" 下拉与 "+" 菜单斜杠指令点选（from_add_menu=true 时带参命令回填草稿前缀并聚焦）
bool executeComposerSlashPick(const std::shared_ptr<AppController>& ctrl,
                              const ComposerBinding& binding,
                              const el::ui::MentionItem& item,
                              bool from_add_menu,
                              size_t trig_pos,
                              size_t query_end,
                              el::State<uint64_t> focus_seq);

// 共享蓝色 Plan 模式激活胶囊（悬停切关闭图标，点击退出目标会话 Plan 模式）
void renderPlanModeActivePill(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              std::function<void()> on_exit);

// 共享无状态多行 Mention 编辑器（含 / @ 补全、目录 Tab 钻取与面包屑、行内引用高亮、文件/图片粘贴拖放与右键菜单）
void renderComposerMentionEditor(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 const ComposerBinding& binding,
                                 el::NodeRef card_anchor,
                                 el::State<uint64_t> focus_seq,
                                 el::State<bool> add_menu_open,
                                 el::State<int> add_menu_active,
                                 el::State<float> add_menu_scroll,
                                 const std::vector<el::ui::MentionItem>& add_menu_items,
                                 std::function<void(const el::ui::MentionItem&)> on_exec_add_item,
                                 std::wstring_view placeholder,
                                 int min_lines,
                                 int max_lines,
                                 float min_height,
                                 el::EventFn extra_keydown = {},
                                 uint64_t move_caret_end_seq = 0,
                                 uint64_t set_caret_seq = 0,
                                 int set_caret_pos = -1,
                                 std::function<void(int caret, int len)> on_caret_extra = {},
                                 std::function<void()> on_draft_edited = {});

}  // namespace dsh::ui
