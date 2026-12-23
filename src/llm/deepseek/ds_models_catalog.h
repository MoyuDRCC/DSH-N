#pragma once

#include "base/result.h"
#include "compat/config_store.h"
#include "net/http_transport.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dsh::llm {

std::string resolveDeepSeekModelListingUrl(std::string_view base_url);

// 解析 GET /models 响应体，过滤出支持 anthropic_messages 且满足 client_requirements["dsh"].min_version 的模型列表
Result<std::vector<compat::ModelDefinition>> parseDeepSeekModelListingJson(
    std::string_view json_body,
    std::string_view client_version = DSH_APP_VERSION);

// 为已知 DeepSeek 内建模型补齐与上游目录一致的推理等级能力（off/low/high/max），供辅助模型选择器发前校验。
void applyBuiltinDeepSeekReasoningEfforts(compat::ModelDefinition& model);

// DeepSeek 动态模型目录（10 分钟 TTL + Stale-While-Revalidate 本地缓存）
class DsModelsCatalog {
public:
  static constexpr int64_t kCacheTtlMs = 10 * 60 * 1000;

  DsModelsCatalog(std::filesystem::path dsh_home,
                  std::shared_ptr<net::IHttpTransport> transport);
  ~DsModelsCatalog();

  DsModelsCatalog(const DsModelsCatalog&) = delete;
  DsModelsCatalog& operator=(const DsModelsCatalog&) = delete;

  // 读取磁盘缓存的模型定义（无论是否过期均可用于立即填充首屏列表）
  std::optional<std::vector<compat::ModelDefinition>> loadCached(std::string_view base_url,
                                                                 bool* out_is_fresh = nullptr) const;

  // 同步执行一次 5s 超时的 GET <origin>/models 请求并更新缓存
  Result<std::vector<compat::ModelDefinition>> fetchAndCache(
      std::string_view base_url,
      const std::vector<std::pair<std::string, std::string>>& auth_headers,
      std::stop_token stop);

  // 若缓存缺失或已超 10 分钟 TTL，在后台单飞拉取并通过回调热更新 ProviderRegistry
  void revalidateInBackgroundIfStale(
      std::string base_url,
      std::vector<std::pair<std::string, std::string>> auth_headers,
      std::function<void(const std::vector<compat::ModelDefinition>&)> on_updated);

private:
  std::filesystem::path cache_path_;
  std::shared_ptr<net::IHttpTransport> transport_;

  mutable std::mutex mu_;
  std::stop_source stop_src_;
  std::atomic<bool> refreshing_{false};
  std::jthread refresh_worker_;
};

}  // namespace dsh::llm
