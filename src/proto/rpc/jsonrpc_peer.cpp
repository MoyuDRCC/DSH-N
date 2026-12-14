#include "proto/rpc/jsonrpc_peer.h"

#include "base/crypto.h"

#include <utility>

namespace dsh::proto::rpc {

namespace {

nlohmann::json normalizeParamsObject(const nlohmann::json& raw_frame) {
  if (!raw_frame.contains("params") || raw_frame["params"].is_null()) {
    return nlohmann::json::object();
  }
  if (raw_frame["params"].is_object()) {
    return raw_frame["params"];
  }
  return nlohmann::json::object();
}

bool isValidJsonRpcId(const nlohmann::json& v) noexcept {
  return v.is_string() || v.is_number_integer() || v.is_number_unsigned();
}

}  // namespace

JsonRpcPeer::JsonRpcPeer(std::shared_ptr<StdioFrameChannel> channel, ThreadPool& worker_pool)
    : channel_(std::move(channel)), worker_pool_(worker_pool) {}

JsonRpcPeer::~JsonRpcPeer() {
  close();
}

void JsonRpcPeer::setRequestHandler(RequestHandler handler) {
  std::scoped_lock lk(handler_mu_);
  request_handler_ = std::move(handler);
}

void JsonRpcPeer::setNotificationHandler(NotificationHandler handler) {
  std::scoped_lock lk(handler_mu_);
  notification_handler_ = std::move(handler);
}

std::string JsonRpcPeer::makeIdKey(const nlohmann::json& id) {
  if (id.is_string()) {
    return "s:" + id.get<std::string>();
  }
  if (id.is_number_integer()) {
    return "i:" + std::to_string(id.get<int64_t>());
  }
  if (id.is_number_unsigned()) {
    return "i:" + std::to_string(id.get<uint64_t>());
  }
  return "raw:" + id.dump();
}

Result<void> JsonRpcPeer::sendRawJson(const nlohmann::json& frame) {
  const std::string serialized = frame.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  std::scoped_lock lk(write_mu_);
  return channel_->writeFrame(serialized);
}

void JsonRpcPeer::runReadLoop() {
  while (!closed_.load(std::memory_order_acquire)) {
    if (stop_after_reply_.load(std::memory_order_acquire)) {
      break;
    }
    auto line = channel_->readFrame();
    if (!line.has_value()) {
      break;
    }

    nlohmann::json frame = nlohmann::json::parse(*line, nullptr, false);
    if (frame.is_discarded() || !frame.is_object()) {
      // 对齐上游 JsonRpcLineTransport：忽略畸形非 JSON 行，不中断传输会话
      continue;
    }

    const bool has_id = frame.contains("id") && isValidJsonRpcId(frame["id"]);
    const bool has_method = frame.contains("method") && frame["method"].is_string();

    if (has_id && has_method) {
      nlohmann::json req_id = frame["id"];
      std::string method = frame["method"].get<std::string>();
      nlohmann::json params = normalizeParamsObject(frame);
      if (method == "shutdown") {
        // shutdown 请求同步标记读循环退出条件，确保回复刷出后无需再次阻塞读 stdin
        stop_after_reply_.store(true, std::memory_order_release);
      }
      dispatchInboundRequest(std::move(req_id), std::move(method), std::move(params));
      continue;
    }

    if (has_id) {
      dispatchInboundResponse(frame["id"], frame);
      continue;
    }

    if (has_method) {
      std::string method = frame["method"].get<std::string>();
      nlohmann::json params = normalizeParamsObject(frame);
      if (method == "$/cancelRequest" && params.contains("id") && isValidJsonRpcId(params["id"])) {
        cancelInboundRequest(params["id"]);
        continue;
      }
      NotificationHandler nh;
      {
        std::scoped_lock lk(handler_mu_);
        nh = notification_handler_;
      }
      if (nh) {
        {
          std::scoped_lock lk(inbound_mu_);
          if (closed_.load(std::memory_order_acquire)) break;
          ++active_dispatches_;
        }
        std::shared_ptr<void> guard(nullptr, [this](void*) noexcept {
          std::scoped_lock lk(inbound_mu_);
          if (active_dispatches_ > 0) --active_dispatches_;
          dispatch_cv_.notify_all();
        });
        worker_pool_.post([this, guard = std::move(guard),
                           nh = std::move(nh), m = std::move(method), p = std::move(params)]() {
          const auto tid = std::this_thread::get_id();
          {
            std::scoped_lock lk(inbound_mu_);
            dispatch_threads_.insert(tid);
          }
          try {
            nh(m, p);
          } catch (...) {
          }
          {
            std::scoped_lock lk(inbound_mu_);
            if (auto it = dispatch_threads_.find(tid); it != dispatch_threads_.end()) {
              dispatch_threads_.erase(it);
            }
          }
        });
      }
    }
  }

  close();
}

void JsonRpcPeer::dispatchInboundRequest(nlohmann::json id,
                                         std::string method,
                                         nlohmann::json params) {
  RequestHandler rh;
  {
    std::scoped_lock lk(handler_mu_);
    rh = request_handler_;
  }
  if (!rh) {
    nlohmann::json err_resp = {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error", {{"code", -32601}, {"message", "method not found: " + method}}},
    };
    (void)sendRawJson(err_resp);
    return;
  }

  const std::string id_key = makeIdKey(id);
  std::stop_source stop_src;
  {
    std::scoped_lock lk(inbound_mu_);
    if (closed_.load(std::memory_order_acquire)) return;
    active_inbound_[id_key] = stop_src;
    ++active_dispatches_;
  }

  std::shared_ptr<void> guard(nullptr, [this, id_key](void*) noexcept {
    std::scoped_lock lk(inbound_mu_);
    active_inbound_.erase(id_key);
    if (active_dispatches_ > 0) --active_dispatches_;
    dispatch_cv_.notify_all();
  });

  worker_pool_.post([this,
                     guard = std::move(guard),
                     rh = std::move(rh),
                     id = std::move(id),
                     method = std::move(method),
                     params = std::move(params),
                     stop_tok = stop_src.get_token()]() {
    const auto tid = std::this_thread::get_id();
    {
      std::scoped_lock lk(inbound_mu_);
      dispatch_threads_.insert(tid);
    }

    nlohmann::json resp = {
        {"jsonrpc", "2.0"},
        {"id", id},
    };
    try {
      nlohmann::json result = rh(method, params, stop_tok);
      resp["result"] = result.is_null() ? nlohmann::json::object() : std::move(result);
    } catch (const JsonRpcErrorException& rpc_err) {
      nlohmann::json err_obj = {
          {"code", rpc_err.code()},
          {"message", rpc_err.what()},
      };
      if (!rpc_err.data().is_null()) {
        err_obj["data"] = rpc_err.data();
      }
      resp["error"] = std::move(err_obj);
    } catch (const std::exception& ex) {
      resp["error"] = {
          {"code", -32603},
          {"message", ex.what()},
      };
    } catch (...) {
      resp["error"] = {
          {"code", -32603},
          {"message", "Unhandled internal error"},
      };
    }

    (void)sendRawJson(resp);
    if (stop_after_reply_.load(std::memory_order_acquire)) {
      channel_->close();
    }

    {
      std::scoped_lock lk(inbound_mu_);
      if (auto it = dispatch_threads_.find(tid); it != dispatch_threads_.end()) {
        dispatch_threads_.erase(it);
      }
    }
  });
}

void JsonRpcPeer::dispatchInboundResponse(const nlohmann::json& id, const nlohmann::json& frame) {
  std::shared_ptr<PendingOutbound> waiter;
  {
    std::scoped_lock lk(pending_mu_);
    auto it = pending_outbound_.find(makeIdKey(id));
    if (it == pending_outbound_.end()) return;
    waiter = std::move(it->second);
    pending_outbound_.erase(it);
  }

  Result<nlohmann::json> outcome = nlohmann::json::object();
  if (frame.contains("error") && frame["error"].is_object()) {
    const auto& err = frame["error"];
    const std::string msg = err.value("message", "JSON-RPC peer error");
    const int code = err.value("code", -32603);
    outcome = Error::make(ErrorDomain::Mcp, "RPC_PEER_ERROR_" + std::to_string(code), msg);
  } else if (frame.contains("result")) {
    outcome = frame["result"];
  }

  {
    std::scoped_lock lk(waiter->mu);
    waiter->outcome = std::move(outcome);
    waiter->settled = true;
  }
  waiter->cv.notify_all();
}

Result<nlohmann::json> JsonRpcPeer::callClient(std::string_view method,
                                               nlohmann::json params,
                                               std::stop_token stop,
                                               int64_t timeout_ms) {
  if (closed_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Mcp, "RPC_CLOSED", "JSON-RPC transport closed");
  }
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "RPC_CALL_CANCELLED", "Outbound RPC call cancelled");
  }

  std::string raw_uuid = crypto::randomUuidV4();
  raw_uuid.erase(std::remove(raw_uuid.begin(), raw_uuid.end(), '-'), raw_uuid.end());
  const std::string req_id = "req_" + raw_uuid;
  const std::string id_key = "s:" + req_id;

  auto waiter = std::make_shared<PendingOutbound>();
  {
    std::scoped_lock lk(pending_mu_);
    if (closed_.load(std::memory_order_acquire)) {
      return Error::make(ErrorDomain::Mcp, "RPC_CLOSED", "JSON-RPC transport closed");
    }
    pending_outbound_[id_key] = waiter;
  }

  nlohmann::json req = {
      {"jsonrpc", "2.0"},
      {"id", req_id},
      {"method", std::string(method)},
      {"params", params.is_null() ? nlohmann::json::object() : std::move(params)},
  };

  if (auto wr = sendRawJson(req); !wr) {
    std::scoped_lock lk(pending_mu_);
    pending_outbound_.erase(id_key);
    return wr.error();
  }

  std::stop_callback on_stop(stop, [this, id_key, waiter]() {
    {
      std::scoped_lock lk(pending_mu_);
      pending_outbound_.erase(id_key);
    }
    {
      std::scoped_lock lk(waiter->mu);
      if (!waiter->settled) {
        waiter->outcome = Error::make(ErrorDomain::Cancelled, "RPC_CALL_CANCELLED",
                                      "Outbound RPC call cancelled");
        waiter->settled = true;
      }
    }
    waiter->cv.notify_all();
  });

  std::unique_lock lk(waiter->mu);
  if (timeout_ms > 0) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const bool done = waiter->cv.wait_until(lk, deadline, [&]() { return waiter->settled; });
    if (!done) {
      lk.unlock();
      {
        std::scoped_lock plk(pending_mu_);
        pending_outbound_.erase(id_key);
      }
      return Error::make(ErrorDomain::Mcp, "RPC_TIMEOUT",
                         "Timed out waiting for JSON-RPC response to '" + std::string(method) + "'");
    }
  } else {
    waiter->cv.wait(lk, [&]() { return waiter->settled; });
  }
  return std::move(waiter->outcome);
}

Result<void> JsonRpcPeer::notifyClient(std::string_view method, const nlohmann::json& params) {
  if (closed_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Mcp, "RPC_CLOSED", "JSON-RPC transport closed");
  }
  nlohmann::json frame = {
      {"jsonrpc", "2.0"},
      {"method", std::string(method)},
  };
  if (!params.is_null()) {
    frame["params"] = params;
  }
  return sendRawJson(frame);
}

void JsonRpcPeer::cancelInboundRequest(const nlohmann::json& id) {
  std::optional<std::stop_source> src;
  {
    std::scoped_lock lk(inbound_mu_);
    auto it = active_inbound_.find(makeIdKey(id));
    if (it != active_inbound_.end()) {
      src = it->second;
    }
  }
  if (src.has_value()) {
    src->request_stop();
  }
}

void JsonRpcPeer::failAllPendingOutbound(std::string_view reason) {
  std::unordered_map<std::string, std::shared_ptr<PendingOutbound>> drained;
  {
    std::scoped_lock lk(pending_mu_);
    drained.swap(pending_outbound_);
  }
  for (auto& [_, waiter] : drained) {
    {
      std::scoped_lock lk(waiter->mu);
      if (!waiter->settled) {
        waiter->outcome = Error::make(ErrorDomain::Mcp, "RPC_CLOSED", std::string(reason));
        waiter->settled = true;
      }
    }
    waiter->cv.notify_all();
  }
}

void JsonRpcPeer::close() noexcept {
  const bool first_close = !closed_.exchange(true, std::memory_order_acq_rel);
  if (first_close) {
    {
      std::scoped_lock lk(handler_mu_);
      request_handler_ = nullptr;
      notification_handler_ = nullptr;
    }
    {
      std::scoped_lock lk(inbound_mu_);
      for (auto& [_, src] : active_inbound_) {
        src.request_stop();
      }
      active_inbound_.clear();
    }
    failAllPendingOutbound("JSON-RPC transport closed");
    channel_->close();
  }

  const auto self_tid = std::this_thread::get_id();
  std::unique_lock lk(inbound_mu_);
  dispatch_cv_.wait(lk, [&]() {
    return active_dispatches_ == 0 || dispatch_threads_.contains(self_tid);
  });
}

}  // namespace dsh::proto::rpc
