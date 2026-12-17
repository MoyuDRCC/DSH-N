#pragma once

#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

struct QuestionOption {
  std::string label;
  std::string description;
  std::string id;  // 可选稳定语义标识（如 "allow_once" / "deny_once"），避免 UI 解析文案
};

struct UserQuestionItem {
  std::string id;                       // 可选稳定问题 ID（如宿主专属 "cua-first-use"）
  std::string header;                   // 短标题标签（如 "存储引擎"）
  std::string question;                 // 完整提问文本
  std::vector<QuestionOption> options;  // 候选选项（UI 自动提供“其他/自由输入”通道）
  bool multi_select = false;
  std::string detail;                   // 可选完整详情正文（如 Plan 方案 Markdown）
  std::string intent_kind;              // 可选交互意图标识（如 "plan-review" / "cua-app-approval" / "cua-system-input"）
  int64_t blocking_timeout_ms = 0;      // >0 时启用宿主独立阻塞超时计时（到期自动取消，不影响其他前台计时）
};

struct UserQuestionResponse {
  bool cancelled = false;
  bool timed_out = false;               // 明确区分阻塞超时与用户主动拒绝/取消，避免超时写入持久拒绝记录
  bool dismissed_by_user = false;       // 仅当由交互 UI 显式回应/Esc 关闭时置 true，排除非交互门禁或停机取消
  // 与 questions 下标一一对应的回答集合（单选为 1 项，多选可多项，也可为自定义输入文本）
  std::vector<std::vector<std::string>> answers;
};

// 宿主专属 Computer Use 首次使用引导卡片鉴别常量（防止普通模型提问复用同一 id 伪造专属卡片）
inline constexpr std::string_view kCuaFirstUseQuestionId = "cua-first-use";
inline constexpr std::string_view kCuaFirstUseAck = "Got it";
inline constexpr std::string_view kCuaFirstUseQuestion = "New feature: computer use";
inline constexpr std::string_view kCuaFirstUseDetail =
    "DeepSeek Harness can now operate desktop apps for you. You will be asked to approve any app "
    "before the agent accesses it, actions run in the background whenever possible without taking "
    "over your mouse or keyboard unless you allow it, and pressing Stop in the conversation stops "
    "all operations. In Plugins \xE2\x86\x92 Computer use, you can turn this feature on or off and "
    "configure app permissions and preferences.";

inline bool isCuaFirstUseQuestionItem(const UserQuestionItem& item) noexcept {
  return item.id == kCuaFirstUseQuestionId &&
         item.intent_kind.empty() &&
         !item.multi_select &&
         item.question == kCuaFirstUseQuestion &&
         item.detail == kCuaFirstUseDetail &&
         item.options.size() == 1 &&
         item.options[0].label == kCuaFirstUseAck;
}

// 宿主用户交互门禁依赖倒置接口（桌面端 elcpp 卡片与 CLI 终端各自实现，零 UI 反向耦合）
class IUserInteractionGate {
public:
  virtual ~IUserInteractionGate() = default;

  virtual UserQuestionResponse askQuestions(
      std::string_view session_id,
      std::string_view call_id,
      const std::vector<UserQuestionItem>& questions,
      std::stop_token stop) = 0;
};

}  // namespace dsh::agent
