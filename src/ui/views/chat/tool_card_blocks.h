#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// 对齐原版 sub-call-activity.ts：17 类程序调用共享活动分类
enum class SubCallActivity : uint8_t {
  Read, Search, Edit, Commands, Web, Agents, Plan, Questions,
  Tasks, Sessions, Computer, Browser, Messages, Skills, Deliverables, Plugins, Workflows,
};

std::optional<SubCallActivity> sharedSubCallActivity(const std::vector<ToolSubCallView>& sub_calls);
std::wstring_view localizeSubCallActivity(SubCallActivity act, bool english);
void renderSubCallActivityIcon(SubCallActivity act, float size, el::Color color);
std::wstring_view localizeSubCallTitle(std::wstring_view wire_name, bool english);

// 对齐原版 ExitCodeBadge：带 4px 红色状态点的中性圆角胶囊（18px 高，显式锁定宽度避免被挤压）
void renderExitCodeBadge(int exit_code, const DshPalette& pal, bool english = false);

// 通用轻量状态胶囊（用于 signal / 无退出码 / 后台运行徽章）
void renderStatusPillBadge(std::wstring_view text, el::Color dot_col, const DshPalette& pal);

// 文件读取结构化代码块（剥离行号与尾部提示、支持折行切换、8+8 头尾折叠与纯净复制）
void renderReadToolBlock(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const std::wstring& out_w,
                         const DshPalette& pal);

// 对齐原版 InspectButton：20px 高、0.5px border-l3 药丸，用于工具展开区跳转轨迹检视
void renderInspectPill(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       std::function<void()> on_click);

// 1.5s 内显示「已复制」对勾反馈的轻量复制按钮（工具卡共享）
void renderCopyWithFeedbackBtn(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               std::wstring text_to_copy,
                               std::wstring_view tip_label);

// 终端 Bash 工具结构化卡片（ANSI 颜色解析、隐藏 exit 0、无输出占位、复制输出带勾选反馈）
void renderBashToolBlock(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const std::wstring& args_w,
                         const std::wstring& out_w,
                         const DshPalette& pal);

// WebSearch / WebFetch 工具结构化卡片（可点击外链、摘要/日期、状态码与截断徽章）
bool renderWebToolBlock(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const std::wstring& args_w,
                        const std::wstring& out_w,
                        const DshPalette& pal,
                        float body_fs);

// Search (grep / glob) 工具结构化卡片（匹配汇总头、按文件分组折叠、行号跳转与 16 行截断展开）
bool renderSearchToolBlock(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const std::wstring& out_w,
                           const DshPalette& pal);

// Todo Diff 工具结构化卡片（汇总完成进度 + 新增/删除/状态迁移明细）
void renderTodoDiffBlock(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const DshPalette& pal);

// 方案审阅历史卡片与提问历史回答卡片
void renderPlanApprovalCard(const std::shared_ptr<AppController>& ctrl,
                            const nlohmann::json& pr,
                            const DshPalette& pal,
                            float body_fs);
void renderAskQuestionHistoryCard(const std::shared_ptr<AppController>& ctrl,
                                  const ChatDisplayItem& item,
                                  const DshPalette& pal);

// 统一 IN / OUT 分栏卡片（复用于通用工具、Diff 错误输出与 PTC 子调用展开）
void renderIoCardBlock(const std::shared_ptr<AppController>& ctrl,
                       const std::wstring& args_w,
                       const std::wstring& out_w,
                       bool is_error,
                       bool tool_done,
                       const DshPalette& pal);

// 通用 / MCP / 子代理工具卡片（键值详情卡内置右上角 Inspect 悬浮槽并返回 true，普通 IN/OUT 返回 false）
bool renderSplitIoToolBlock(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const std::wstring& args_w,
                            const std::wstring& out_w,
                            const DshPalette& pal,
                            bool scope_hovered = false,
                            std::function<void()> on_inspect = {});

}  // namespace dsh::ui
