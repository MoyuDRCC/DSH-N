#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

struct SecretTextSpan {
  std::wstring text;
  std::wstring masked;
  uint64_t secret_id = 0;
  bool is_secret = false;
};

// 检测文本中的敏感密钥令牌（sk-... / ghp_... / xoxb-... / AKIA... / Bearer ... 等）并切分为普通与掩码段，
// 供对话视图渲染行内明暗切换（Eye / EyeOff）按钮
std::vector<SecretTextSpan> splitSecretTextSpans(std::wstring_view text);

bool containsLikelySecret(std::wstring_view text) noexcept;
std::wstring maskUserSecretsForDisplay(std::wstring_view text);

}  // namespace dsh::ui
