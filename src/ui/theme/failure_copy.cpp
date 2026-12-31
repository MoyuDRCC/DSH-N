#include "ui/theme/failure_copy.h"

namespace dsh::ui {

namespace {

struct RuleEntry {
  const char* code;
  FailureCopyRule rule;
};

// 未知失败码按内部错误处理；诊断保留以免排障线索丢失。
constexpr FailureCopyRule kInternal{
    L"DeepSeek Harness 内部出错",
    L"DeepSeek Harness hit an internal error",
    L"请重新发送；多次出现时，请反馈并附上详情",
    L"Send again; if it keeps happening, report it with the details",
    true};

constexpr FailureCopyRule kHttpStatus{
    L"模型服务拒绝了请求（HTTP {status}）",
    L"The model service rejected the request (HTTP {status})",
    L"请检查 API 地址和模型",
    L"Check the base URL and model",
    true};

constexpr RuleEntry kRules[] = {
    {"MISSING_CREDENTIAL", FailureCopyRule{L"尚未配置 API 密钥", L"No API key is set", L"请在「设置 → 模型」中添加，或改选其他可用模型", L"Add one in Settings → Models, or choose another available model", false}},
    {"INVALID_CREDENTIAL", FailureCopyRule{L"API 密钥格式不正确", L"The API key is malformed", L"请在「设置 → 模型」中重新填写", L"Enter it again in Settings → Models", false}},
    {"AUTH", FailureCopyRule{L"API 密钥无效或没有权限", L"The API key is invalid or lacks permission", L"请在「设置 → 模型」中检查密钥和 API 地址", L"Check the key and base URL in Settings → Models", false}},
    {"ACCOUNT_SIGN_IN_REQUIRED", FailureCopyRule{L"需要登录 DeepSeek 账号", L"Sign-in to a DeepSeek account is required", L"请登录后重新发送；如已登录，请检查 API 地址", L"Sign in and send again; if you are signed in, check the base URL", false}},
    {"ACCOUNT_TOKEN_INVALID", FailureCopyRule{L"DeepSeek 账号登录已失效", L"Your DeepSeek sign-in has expired", L"请重新登录后再发送", L"Sign in again, then resend", false}},
    {"QUOTA", FailureCopyRule{L"API 余额或额度已用完", L"The API balance or quota is used up", L"请到模型服务商处充值，或改选其他模型", L"Top up with the model provider, or choose another model", false}},
    {"ACCOUNT_QUOTA", FailureCopyRule{L"DeepSeek 账号没有可用余额", L"Your DeepSeek account has no balance available", L"请充值后重新发送，或改选其他模型", L"Top up and send again, or choose another model", false}},
    {"TRANSPORT", FailureCopyRule{L"连接模型服务失败", L"Could not connect to the model service", L"请检查网络、代理或安全软件后重试", L"Check your network, proxy, or security software, then try again", true}},
    {"TIMEOUT", FailureCopyRule{L"模型服务长时间没有响应", L"The model service stopped responding", L"请稍后重试", L"Try again later", true}},
    {"STREAM_CLOSED", FailureCopyRule{L"模型回复中途断开", L"The reply was cut off", L"请重试", L"Try again", false}},
    {"RATE_LIMIT", FailureCopyRule{L"请求太频繁", L"Too many requests", L"请稍等片刻后重试", L"Wait a moment, then try again", true}},
    {"SERVER", FailureCopyRule{L"模型服务暂时出错", L"The model service had a temporary error", L"请稍后重试", L"Try again later", true}},
    {"EMPTY_RESPONSE", FailureCopyRule{L"模型没有返回内容", L"The model returned no content", L"请重试", L"Try again", false}},
    {"INVALID_TOOL_ARGUMENTS", FailureCopyRule{L"模型生成的工具参数有误", L"The model produced invalid tool arguments", L"请重试", L"Try again", true}},
    {"MALFORMED_RESPONSE", FailureCopyRule{L"模型服务返回了无法识别的内容", L"The model service returned an unreadable response", L"请重新发送；多次出现时，请检查 API 地址", L"Send again; if it keeps happening, check the base URL", true}},
    {"INVALID_RESPONSE", FailureCopyRule{L"模型服务返回了无法识别的内容", L"The model service returned an unreadable response", L"请重新发送；多次出现时，请检查 API 地址", L"Send again; if it keeps happening, check the base URL", true}},
    {"PI_AI_ERROR", FailureCopyRule{L"模型服务返回了错误", L"The model service returned an error", L"请重新发送，或改选其他模型", L"Send again, or choose another model", true}},
    {"NO_ADAPTER", FailureCopyRule{L"当前模型的提供商不可用", L"This model’s provider is unavailable", L"请改选其他模型", L"Choose another model", false}},
    {"UNKNOWN_MODEL", FailureCopyRule{L"找不到当前模型", L"This model could not be found", L"请改选其他模型", L"Choose another model", false}},
    {"MODEL_UNSUPPORTED", FailureCopyRule{L"当前版本不支持这个模型", L"This version does not support the model", L"请改选其他模型", L"Choose another model", false}},
    {"CLIENT_UPGRADE_REQUIRED", FailureCopyRule{L"这个模型需要更新版本的 DeepSeek Harness", L"This model needs a newer version of DeepSeek Harness", L"请升级，或改选其他模型", L"Upgrade, or choose another model", true}},
    {"UNSUPPORTED_REASONING_EFFORT", FailureCopyRule{L"当前模型不支持所选的推理等级", L"This model does not support the selected reasoning effort", L"请重新选择推理等级", L"Choose another effort level", false}},
    {"INVALID_CONFIG", FailureCopyRule{L"当前模型的配置有误", L"This model is misconfigured", L"请在「设置 → 模型」中检查", L"Check it in Settings → Models", true}},
    {"CONTEXT_WINDOW_EXCEEDED", FailureCopyRule{L"对话内容超出模型的长度上限", L"The conversation exceeds the model’s context limit", L"请用 /compact 压缩后重新发送，或新建会话", L"Run /compact and send again, or start a new session", true}},
    {"MODEL_SWITCH_COMPACTION_FAILED", FailureCopyRule{L"切换模型前压缩对话失败", L"Compacting the conversation for the new model failed", L"请重新发送，或选择上下文更长的模型", L"Send again, or choose a model with a larger context window", true}},
    {"CONTENT_REFUSED", FailureCopyRule{L"内容未通过 DeepSeek 安全审核", L"DeepSeek’s content safety review declined this request", L"请修改后重新发送", L"Edit your message and send again", true}},
    {"UNSUPPORTED_CONTENT", FailureCopyRule{L"当前模型无法处理对话中的部分内容（如图片）", L"This model cannot process some of the content, such as images", L"请改选其他模型", L"Choose another model", true}},
    {"FILES_API", FailureCopyRule{L"图片上传失败", L"The image upload failed", L"请重新发送", L"Send again", true}},
    {"IMAGE_OFFLOAD_REQUIRED", FailureCopyRule{L"对话中的图片过多", L"The conversation has too many images", L"请减少图片，或新建会话", L"Remove some images, or start a new session", false}},
    {"INVALID_REQUEST", FailureCopyRule{L"模型服务无法处理这次请求", L"The model service could not process this request", L"请改选其他模型，或新建会话", L"Choose another model, or start a new session", true}},
    {"ABORTED", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"INVALID_MODEL_CONTEXT", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"INVALID_MODEL_INFO", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"INVALID_MODEL_MAX_TOKENS", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"INVALID_MODEL_REASONING", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"INVALID_PREPARED_CALL", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"INVALID_REPLAY_STATE", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"REQUEST_EXTENSION", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"REQUEST_HEADERS", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"UNKNOWN", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"UNSUPPORTED_OPTION", FailureCopyRule{L"DeepSeek Harness 内部出错", L"DeepSeek Harness hit an internal error", L"请重新发送；多次出现时，请反馈并附上详情", L"Send again; if it keeps happening, report it with the details", true}},
    {"ACCOUNT_SIGNED_OUT", FailureCopyRule{L"任务已因退出 DeepSeek 登录而停止。", L"Stopped because you signed out of DeepSeek.", nullptr, nullptr, false}},
    {"INTERRUPTED", FailureCopyRule{L"DSH 进程在本轮完成前退出（例如被强制结束、崩溃或关闭超时），重新启动后本轮已中止。未完成的工具调用结果未知。", L"The DSH process exited before this turn finished.", nullptr, nullptr, false}},
    {"ACCOUNT_EXPIRED", FailureCopyRule{L"登录信息已失效，请重新登录 DeepSeek。", L"Session expired. Please sign in to DeepSeek again.", nullptr, nullptr, false}},
};

// 未列出的 HTTP_ 状态沿用上游 HTTP 模板；只有纯数字状态才命中，避免把 HTTP_ 前缀的其它码误判。
bool parseHttpStatus(std::string_view code, std::string_view* status) noexcept {
  constexpr std::string_view kPrefix = "HTTP_";
  if (!code.starts_with(kPrefix)) return false;
  const std::string_view digits = code.substr(kPrefix.size());
  if (digits.empty()) return false;
  for (const char c : digits) {
    if (c < '0' || c > '9') return false;
  }
  if (status) *status = digits;
  return true;
}

}  // namespace

const FailureCopyRule& failureCopyRule(std::string_view code, std::string_view* http_status) noexcept {
  if (http_status) *http_status = {};
  if (parseHttpStatus(code, http_status)) return kHttpStatus;
  for (const auto& entry : kRules) {
    if (code == entry.code) return entry.rule;
  }
  return kInternal;
}

std::wstring formatFailureCopyText(std::string_view code, bool english) {
  std::string_view status;
  const FailureCopyRule& rule = failureCopyRule(code, &status);
  std::wstring cause = english ? rule.cause_en : rule.cause_zh;
  if (!status.empty()) {
    const std::wstring placeholder = L"{status}";
    if (const auto pos = cause.find(placeholder); pos != std::wstring::npos) {
      cause.replace(pos, placeholder.size(), utf::utf8ToWide(status));
    }
  }
  if (rule.action_zh == nullptr) return cause;
  const std::wstring action = english ? rule.action_en : rule.action_zh;
  return english ? (cause + L". " + action + L".") : (cause + L"，" + action);
}

}  // namespace dsh::ui
