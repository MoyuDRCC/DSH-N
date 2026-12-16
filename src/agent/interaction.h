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
};

struct UserQuestionItem {
  std::string header;                   // 短标题标签（如 "存储引擎"）
  std::string question;                 // 完整提问文本
  std::vector<QuestionOption> options;  // 候选选项（UI 自动提供“其他/自由输入”通道）
  bool multi_select = false;
  std::string detail;                   // 可选完整详情正文（如 Plan 方案 Markdown）
  std::string intent_kind;              // 可选交互意图标识（如 "plan-review"）
};

struct UserQuestionResponse {
  bool cancelled = false;
  // 与 questions 下标一一对应的回答集合（单选为 1 项，多选可多项，也可为自定义输入文本）
  std::vector<std::vector<std::string>> answers;
};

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
