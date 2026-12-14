#include "plugin/builtins/builtin_registrars.h"

#include "agent/system_prompt.h"
#include "compat/session_types.h"

namespace dsh::plugin {
namespace {

// 对齐原版 @deepseek-ai/dsh-client-ui-sidechat/src/policy.ts 的默认只读侧边对话提示词
constexpr const char* kSidechatPolicyPrompt =
    "This is a side conversation forked from the main conversation at the point above.\n"
    "Messages and tool calls here do not appear in the main conversation, though workspace edits affect the shared files.\n"
    "Answer the user's side question directly using read-only inspection by default; do not modify files or run mutating commands unless the user explicitly asks.";

// 可选实验性侧边对话插件（默认关闭，对齐原版 packages/experimental/client-ui-sidechat）
class SidechatPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    // 仅在启用插件且会话 origin == "side" 时注入 sidechat:policy；停用插件或分支回主会话后由对账逻辑自动下发退役说明
    ctx.intercept<agent::SessionBootstrapContext>(
        [](agent::SessionBootstrapContext& boot, const std::function<void()>& next) {
          if (compat::isSideOrigin(boot.session.origin)) {
            boot.extra_items.push_back(agent::SessionBootstrapItem{
                "system-prompt",
                "sidechat:policy",
                kSidechatPolicyPrompt,
                {},
                agent::SessionBootstrapItem::Target::SystemPrompt,
                agent::SectionOrders::kSidechatPolicy,
                false,
            });
          }
          next();
        });

    agent::SlashCommandSpec cmd{
        "side",
        {},
        "从当前对话位置分叉出侧边对话并在右侧栏打开",
        "Branch the conversation into a side conversation in the right sidebar",
        "/side [prompt]",
    };
    ctx.registerSlashCommand(std::move(cmd),
                             [](const agent::SlashCommandInvocation&) -> Result<agent::SlashCommandOutcome> {
                               return agent::SlashCommandOutcome{
                                   agent::SlashCommandOutcome::Kind::HandledLocally,
                                   "请在桌面端右侧栏中使用 /side 开启侧边对话",
                               };
                             });
    return Result<void>::success();
  }
};

}  // namespace

void registerSidechatPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "sidechat";
  m.package_name = "@deepseek-ai/dsh-client-ui-sidechat";
  m.icon = "sidechat";
  m.experimental = true;
  m.listed_by_default = false;
  m.hidden_until_enabled = true;
  m.default_enabled = false;
  m.name_zh = "侧边对话";
  m.name_en = "Side conversations";
  m.desc_zh = "从当前对话位置创建分支对话，并在右侧栏中继续。";
  m.desc_en = "Branch the conversation at its current point and continue it in the right sidebar.";
  m.detail_zh =
      "## 侧边对话 (`@deepseek-ai/dsh-client-ui-sidechat`)\n\n"
      "新增 `/side` 命令、右侧栏开始页的「侧边对话」入口卡片、消息选区悬浮胶囊的「侧边对话」操作以及 `Ctrl+Alt+S` 快捷键，"
      "在当前对话最新事件处分叉出独立侧栏子对话并在右侧栏中继续探讨。";
  m.detail_en =
      "## Side conversations (`@deepseek-ai/dsh-client-ui-sidechat`)\n\n"
      "Adds the `/side` command, the right-sidebar Start card, the message-selection pill action, and `Ctrl+Alt+S` "
      "to branch the current conversation into a side conversation tab in the right sidebar.";
  m.declared_components = {
      {"command", "/side", "Branch the conversation at its current point into a side conversation", true, false,
       "从当前对话位置分叉出侧边对话并在右侧栏打开"},
      {"service", "sidechat:policy", "Read-only default system prompt guidance for side conversations", true, false,
       "侧边对话默认只读策略系统提示词与停用退役说明"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SidechatPlugin>(); });
}

}  // namespace dsh::plugin
