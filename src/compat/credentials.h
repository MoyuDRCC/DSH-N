#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::compat {

enum class CredentialSource : uint8_t {
  ManagedFile,  // $DSH_HOME/.credentials.yaml
  ProcessEnv,   // 继承的进程环境变量
  ProjectDotEnv,// <cwd>/.env
  HomeDotEnv,   // $DSH_HOME/.env
};

struct ResolvedCredential {
  SecretString secret;
  CredentialSource source = CredentialSource::ManagedFile;
};

struct CredentialStatusInfo {
  bool configured = false;
  CredentialSource source = CredentialSource::ManagedFile;
  std::string masked;           // 仅 ManagedFile 提供掩码预览，绝不暴露明文
  bool has_env_fallback = false; // 进程环境或 .env 中是否存在该凭据回退（清除托管密钥后仍可用）
};

// 文档被拒绝的原因分类（对应上游 credentials-local/document-recovery）。
// 任何字段都不得携带文档中的原始值：entry 的 key 仅在名称通过所在节语法后才填写，
// 其余情况只保留从 1 开始的行列号。
enum class CredentialsIssueKind : uint8_t { Syntax, Version, Entry, Content };
struct CredentialsDocumentIssue {
  CredentialsIssueKind kind = CredentialsIssueKind::Content;
  std::optional<std::string> section;  // Entry："refs" 或 "records"
  std::optional<std::string> key;      // Entry：通过节语法的条目名；不合规名称留空
  std::optional<size_t> line;          // 从 1 开始
  std::optional<size_t> column;        // 从 1 开始
};
struct CredentialsDocumentFailure {
  std::filesystem::path path;
  CredentialsDocumentIssue issue;
};

// $DSH_HOME/.credentials.yaml 管理与多层回退解析：
// 优先级：.credentials.yaml > Process Env > <cwd>/.env > $DSH_HOME/.env
// POSIX 严格断言 0600；写入使用 Protocol A 锁（等待上限 30s）并保留原文件注释与未知键。
class CredentialStore {
public:
  explicit CredentialStore(std::filesystem::path dsh_home,
                           std::optional<std::filesystem::path> project_cwd = std::nullopt);

  // 独立凭据文件模式：仅读写指定 YAML 文件本身，不回退环境变量或 .env（供 DSH-N 独有子系统隔离使用）
  static CredentialStore managedFileOnly(std::filesystem::path file_path);

  const std::filesystem::path& filePath() const noexcept { return file_path_; }

  // 按四层优先级解析凭据引用（如 "DEEPSEEK_API_KEY"、"OPENAI_API_KEY"）
  Result<std::optional<ResolvedCredential>> resolve(std::string_view ref) const;

  // 查询凭据状态与安全掩码摘要（供设置页模型编辑器展示，不暴露完整密钥）
  Result<CredentialStatusInfo> describe(std::string_view ref) const;
  static std::string maskSecretPreview(std::string_view secret);

  // 列举 .credentials.yaml 中已保存的 ref 名称（绝不返回明文值）
  Result<std::vector<std::string>> listManagedRefs() const;

  // 校验 refs 键名是否符合 POSIX 标识符规范（^[A-Za-z_][A-Za-z0-9_]*$）
  static bool isValidRefName(std::string_view ref) noexcept;

  // 校验 records 键名是否符合规范（<scope>/<id>，每段 ^[a-z][a-z0-9-]*$）
  static bool isValidRecordKey(std::string_view key) noexcept;
  static std::string normalizeCredentialKeySegment(std::string_view raw);

  // 写入或更新 .credentials.yaml 中的某个 ref（POSIX 强制 0600，Protocol A 30s 锁）
  Result<void> setRef(std::string_view ref, std::string_view secret_value);

  // 删除 .credentials.yaml 中的某个 ref
  Result<void> unsetRef(std::string_view ref);

  // records.<scope>/<id> (kind: grant) 兼容读写接口
  // 用于持久化 deepseek-account-platform/default、device 及 mcp-client/<id> OAuth 授权
  using GrantPayload = std::unordered_map<std::string, std::string>;
  Result<std::optional<GrantPayload>> readGrantRecord(std::string_view key) const;
  Result<void> writeGrantRecord(std::string_view key, const GrantPayload& payload);
  Result<std::optional<nlohmann::json>> readGrantJsonRecord(std::string_view key) const;
  Result<void> writeGrantJsonRecord(std::string_view key, const nlohmann::json& payload);
  // 单次 30s 跨进程文件锁内完成原子读-改-写：fn 返回 nullopt 时删除，返回变化后的 JSON 对象时写回
  Result<void> modifyGrantJsonRecord(
      std::string_view key,
      std::function<Result<std::optional<nlohmann::json>>(const std::optional<nlohmann::json>& current)> fn);
  Result<void> deleteRecord(std::string_view key);

  // api-key 记录（kind: api-key + key）：交互式密钥登录产出的凭据，写入/读回单个密钥
  Result<std::optional<std::string>> readApiKeyRecord(std::string_view key) const;
  using ApiKeyEnvMap = std::vector<std::pair<std::string, std::string>>;
  // api-key 记录里的 env 映射（如 CLOUDFLARE_ACCOUNT_ID）；无 env 字段返回空表
  Result<ApiKeyEnvMap> readApiKeyRecordEnv(std::string_view key) const;
  Result<void> writeApiKeyRecord(std::string_view key, std::string_view secret,
                                 const ApiKeyEnvMap& env = {});
  // 完整形状：key 可缺省（Bedrock 凭据链 / Vertex ADC 的 api-key 记录只有 env 或什么都没有）
  struct ApiKeyRecordView {
    std::optional<std::string> key;
    ApiKeyEnvMap env;
  };
  Result<std::optional<ApiKeyRecordView>> readApiKeyRecordFields(std::string_view key) const;
  Result<void> writeApiKeyRecordFields(std::string_view key, std::optional<std::string> secret,
                                       const ApiKeyEnvMap& env);

  // 解析 dotenv 文件（公开供单测验证）
  static std::unordered_map<std::string, std::string> parseDotEnv(std::string_view text);

  // 检查凭据文档：不存在、空文档或合法文档返回 nullopt；内容被本版本拒绝时返回失败身份。
  // 内容问题使用 CREDENTIALS_DOCUMENT_INVALID；文件读取或 POSIX 权限问题返回既有读取错误。
  // 所有读写入口都先经过同一严格分类器，损坏文档不会再被宽松解析或静默覆盖。
  static Result<std::optional<CredentialsDocumentFailure>> inspectDocument(
      const std::filesystem::path& file_path);

  // 生成给日志/诊断报告的错误摘要：只含路径与分类原因，绝不包含文档原文。
  static std::string describeDocumentFailure(const CredentialsDocumentFailure& failure);

  // 把被拒绝的文档原子移开为 <path>.bak-<Unix 毫秒>[-序号]；文档不存在返回 nullopt。
  // 持写锁期间改名，失败返回 CREDENTIALS_DOCUMENT_RESET_FAILED 且原文件保持原位。
  static Result<std::optional<std::filesystem::path>> resetDocument(
      const std::filesystem::path& file_path);

  // 重启命令行取值：始终移除 --credentials-reset；notice 为真时在末尾追加一次，供重置后重启的一次性提示。
  static std::wstring relaunchCommandLine(std::wstring_view command_line, bool credentials_reset_notice);

private:
  struct ManagedOnlyTag {};
  CredentialStore(ManagedOnlyTag, std::filesystem::path file_path);

  Result<void> assertOwnerOnly() const;
  // 读取并严格校验托管文档：返回去除 BOM 的文本；内容被拒绝时返回 CREDENTIALS_DOCUMENT_INVALID。
  Result<std::optional<std::string>> readValidatedDocument() const;
  Result<std::unordered_map<std::string, std::string>> readManagedRefs() const;
  std::optional<ResolvedCredential> resolveFromEnvLayers(std::string_view ref) const;

  std::filesystem::path dsh_home_;
  std::filesystem::path file_path_;
  std::optional<std::filesystem::path> project_cwd_;
  bool managed_file_only_ = false;
};

}  // namespace dsh::compat
