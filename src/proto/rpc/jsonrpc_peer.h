#pragma once

#include "base/result.h"
#include "base/thread_pool.h"
#include "proto/rpc/stdio_frame_channel.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace dsh::proto::rpc {

// 结构化 JSON-RPC 2.0 协议异常：处理器抛出时精确序列化对应错误码与可选 data
class JsonRpcErrorException : public std::runtime_error {
public:
  JsonRpcErrorException(int code, std::string message, nlohmann::json data = nullptr)
      : std::runtime_error(std::move(message)), code_(code), data_(std::move(data)) {}

  int code() const noexcept { return code_; }
  const nlohmann::json& data() const noexcept { return data_; }

  static JsonRpcErrorException invalidParams(std::string message) {
    return JsonRpcErrorException(-32602, std::move(message));
  }
  static JsonRpcErrorException methodNotFound(std::string message) {
    return JsonRpcErrorException(-32601, std::move(message));
  }
  static JsonRpcErrorException internalError(std::string message) {
    return JsonRpcErrorException(-32603, std::move(message));
  }

private:
  int code_ = -32603;
  nlohmann::json data_;
};

// 全双工 JSON-RPC 2.0 端点：
// - 读线程仅负责拆帧与响应唤醒，入站请求与通知投递至 worker_pool 执行；
// - 支持工具/审批线程在请求执行中途反向调用 callClient() 等待宿主响应而不死锁；
// - write_mu_ 严格位于全局锁序最底层，锁内仅执行字节流写出。
class JsonRpcPeer {
public:
  using RequestHandler = std::function<nlohmann::json(
      std::string_view method, const nlohmann::json& params, std::stop_token stop)>;
  using NotificationHandler = std::function<void(
      std::string_view method, const nlohmann::json& params)>;

  JsonRpcPeer(std::shared_ptr<StdioFrameChannel> channel, ThreadPool& worker_pool);
  ~JsonRpcPeer();

  JsonRpcPeer(const JsonRpcPeer&) = delete;
  JsonRpcPeer& operator=(const JsonRpcPeer&) = delete;

  void setRequestHandler(RequestHandler handler);
  void setNotificationHandler(NotificationHandler handler);

  // 标记在当前请求回包刷出后立即退出读循环（供 shutdown 请求在 Windows 匿名管道下无挂死退出）
  void requestStopAfterReply() noexcept { stop_after_reply_.store(true, std::memory_order_release); }

  // 阻塞运行主读循环直至对端 EOF、调用 close() 或触发 stop_after_reply_
  void runReadLoop();

  // 向客户端发起反向 JSON-RPC 请求并等待回包（支持 stop_token 即时取消与有界超时，默认 60s）
  Result<nlohmann::json> callClient(std::string_view method,
                                    nlohmann::json params,
                                    std::stop_token stop = {},
                                    int64_t timeout_ms = 60'000);

  // 向客户端发送单向 JSON-RPC 通知
  Result<void> notifyClient(std::string_view method,
                            const nlohmann::json& params = nlohmann::json::object());

  // 取消指定入站请求（如收到 $/cancelRequest 时）
  void cancelInboundRequest(const nlohmann::json& id);

  void close() noexcept;

private:
  struct PendingOutbound {
    std::mutex mu;
    std::condition_variable cv;
    bool settled = false;
    Result<nlohmann::json> outcome = Error::make(ErrorDomain::Mcp, "RPC_UNSETTLED", "Unsettled");
  };

  static std::string makeIdKey(const nlohmann::json& id);
  Result<void> sendRawJson(const nlohmann::json& frame);
  void dispatchInboundRequest(nlohmann::json id, std::string method, nlohmann::json params);
  void dispatchInboundResponse(const nlohmann::json& id, const nlohmann::json& frame);
  void failAllPendingOutbound(std::string_view reason);

  std::shared_ptr<StdioFrameChannel> channel_;
  ThreadPool& worker_pool_;

  std::mutex handler_mu_;
  RequestHandler request_handler_;
  NotificationHandler notification_handler_;

  std::mutex pending_mu_;
  std::unordered_map<std::string, std::shared_ptr<PendingOutbound>> pending_outbound_;

  std::mutex inbound_mu_;
  std::condition_variable dispatch_cv_;
  size_t active_dispatches_ = 0;
  std::unordered_multiset<std::thread::id> dispatch_threads_;
  std::unordered_map<std::string, std::stop_source> active_inbound_;

  // 全局叶锁（严禁在持有 write_mu_ 期间获取任何上层锁）
  std::mutex write_mu_;

  std::atomic<bool> closed_{false};
  std::atomic<bool> stop_after_reply_{false};
};

}  // namespace dsh::proto::rpc
