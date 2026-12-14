#pragma once

#include "base/result.h"
#include "llm/deepseek/image_normalizer.h"
#include "net/http_transport.h"

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::llm {

// 对齐上游 @deepseek-ai/dsh-llm-deepseek files-v3.json 记录结构（时间戳均为毫秒）
struct DeepSeekUploadRecord {
  std::string scope;          // 64-hex SHA256(messagesApiRoot + '\0' + sortedAuthHeadersJson)
  std::string attachment_id;  // "sha256:<64hex>"
  std::string variant_id;     // "sha256:<64hex>"
  std::string file_id;
  int64_t bytes = 0;
  int64_t created_at_ms = 0;
  int64_t expires_at_ms = 0;
};

struct DeepSeekFilePolicy {
  int64_t expires_after_seconds = 7 * 24 * 3600;  // 7 天有效期
  int64_t refresh_margin_ms = 10 * 60 * 1000;     // 剩余有效期 > 10 分钟方可复用
  int quota_cleanup_batch = 100;                  // 配额满时每次回收最旧 100 个 dsh- 文件
  int64_t upload_timeout_ms = 30'000;
};

std::string resolveMessagesApiRoot(std::string_view base_url);
std::string computeDeepSeekFileScope(std::string_view base_url,
                                     const std::vector<std::pair<std::string, std::string>>& auth_headers);
bool isDeepSeekStaleFileIdError(std::string_view error_detail) noexcept;

// DeepSeek Files API 上传缓存、进程内 Singleflight 去重、配额自愈与失效剔除服务
class DsFilesService {
public:
  DsFilesService(std::filesystem::path dsh_home, std::shared_ptr<net::IHttpTransport> transport);
  ~DsFilesService();

  // 查询或上传单个已归一化图像变体，返回可复用的远端 file_id
  Result<DeepSeekUploadRecord> ensureUploaded(
      const NormalizedImageVariant& variant,
      std::string_view base_url,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      std::stop_token stop,
      const DeepSeekFilePolicy& policy = {});

  // 当 /v1/messages 拒绝某个失效/过期 file_id 时从本地 files-v3.json 精准剔除对应项
  void invalidateMappings(
      std::string_view base_url,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      const std::vector<std::pair<std::string, std::string>>& variant_and_file_ids);

private:
  std::vector<DeepSeekUploadRecord> loadIndexUnlocked() const;
  Result<DeepSeekUploadRecord> commitRecordLocked(const DeepSeekUploadRecord& candidate,
                                                  int64_t now_ms,
                                                  int64_t refresh_margin_ms);

  Result<DeepSeekUploadRecord> performUploadWithQuotaRecovery(
      const NormalizedImageVariant& variant,
      const std::string& api_root,
      const std::string& scope,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      const DeepSeekFilePolicy& policy,
      std::stop_token stop);

  Result<DeepSeekUploadRecord> uploadOnceHttp(
      const NormalizedImageVariant& variant,
      const std::string& api_root,
      const std::string& scope,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      const DeepSeekFilePolicy& policy,
      std::stop_token stop);

  int reclaimOldestOwnedFiles(
      const std::string& api_root,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      int max_delete,
      std::stop_token stop);

  void deleteRemoteFileBestEffort(
      const std::string& api_root,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      std::string_view file_id,
      std::stop_token stop);

  std::filesystem::path index_path_;
  std::shared_ptr<net::IHttpTransport> transport_;

  std::mutex inflight_mu_;
  std::unordered_map<std::string, std::shared_future<Result<DeepSeekUploadRecord>>> inflight_;
  std::mutex quota_mu_;

  std::stop_source shutdown_stop_;
  std::mutex workers_mu_;
  std::condition_variable workers_cv_;
  size_t active_workers_ = 0;
};

}  // namespace dsh::llm
