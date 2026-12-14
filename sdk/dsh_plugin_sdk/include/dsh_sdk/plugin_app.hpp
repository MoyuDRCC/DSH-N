#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dsh::sdk {

struct ToolDef {
  std::string name;
  std::string description;
  nlohmann::json input_schema = nlohmann::json::object();
  bool read_only = false;
};

struct InitInfo {
  std::string plugin_id;
  nlohmann::json config = nlohmann::json::object();
  std::string theme = "light";
  std::string lang = "zh";
};

// DSH-N 原生插件极简 SDK：
// 基于 Stdio NDJSON 全双工 JSON-RPC 2.0，独立读循环 + 工作线程池，
// 支持 MCP 工具、UI RPC、原生槽位贡献/交互、宿主事件订阅、Agent Hook、动态命令及同步反向调用宿主动作。
class PluginApp {
public:
  using ToolHandler = std::function<std::string(const nlohmann::json& args)>;
  using UiHandler = std::function<nlohmann::json(const nlohmann::json& params)>;
  using HookHandler = std::function<nlohmann::json(const nlohmann::json& payload)>;
  using CommandHandler = std::function<nlohmann::json(const nlohmann::json& payload)>;

  PluginApp(std::string name, std::string version)
      : name_(std::move(name)), version_(std::move(version)) {}

  void addTool(ToolDef def, ToolHandler handler) {
    std::scoped_lock lk(reg_mu_);
    const std::string key = def.name;
    tool_order_.push_back(key);
    tools_[key] = ToolEntry{std::move(def), std::move(handler)};
  }

  void addUiMethod(std::string method, UiHandler handler) {
    std::scoped_lock lk(reg_mu_);
    ui_handlers_[std::move(method)] = std::move(handler);
  }

  void addHook(std::string hook_name, HookHandler handler) {
    std::scoped_lock lk(reg_mu_);
    hook_handlers_[std::move(hook_name)] = std::move(handler);
  }

  void addCommand(std::string command_name, CommandHandler handler) {
    std::scoped_lock lk(reg_mu_);
    command_handlers_[std::move(command_name)] = std::move(handler);
  }

  void onInitialize(std::function<void(const InitInfo&)> fn) { on_init_ = std::move(fn); }
  void onSessionEvent(std::function<void(const std::string&, const std::string&, const nlohmann::json&)> fn) {
    on_session_event_ = std::move(fn);
  }
  void onSlotAction(std::function<void(const std::string&, const std::string&, const nlohmann::json&)> fn) {
    on_slot_action_ = std::move(fn);
  }
  void onHostEvent(std::function<void(const std::string&, const nlohmann::json&)> fn) {
    on_host_event_ = std::move(fn);
  }
  void onConfigChanged(std::function<void(const nlohmann::json&)> fn) { on_config_changed_ = std::move(fn); }
  void onUiContext(std::function<void(const std::string&, const std::string&)> fn) { on_ui_context_ = std::move(fn); }
  void onShutdown(std::function<void()> fn) { on_shutdown_ = std::move(fn); }

  // ---- 单向通知宿主与 WebView ----
  void emitUiEvent(std::string_view topic, const nlohmann::json& payload = nlohmann::json::object()) {
    sendNotification("notifications/dsh/ui_event", {{"topic", std::string(topic)}, {"payload", payload}});
  }

  void emitContribution(const nlohmann::json& payload) {
    sendNotification("notifications/dsh/contribution_changed", payload);
  }

  void hostToast(std::string_view message,
                 std::string_view tone = "info",
                 std::string_view action_label = {},
                 std::string_view action_id = {},
                 const nlohmann::json& action_payload = nlohmann::json::object()) {
    nlohmann::json params = {{"message", std::string(message)}, {"tone", std::string(tone)}};
    if (!action_label.empty() && !action_id.empty()) {
      params["actionLabel"] = std::string(action_label);
      params["actionId"] = std::string(action_id);
      params["actionPayload"] = action_payload;
    }
    sendNotification("notifications/dsh/toast", params);
  }

  // ---- 通用反向宿主 RPC 调用（支持长交互超时） ----
  nlohmann::json callHost(std::string_view method,
                          const nlohmann::json& params = nlohmann::json::object(),
                          std::chrono::seconds timeout = std::chrono::seconds(30)) {
    const uint64_t cid = next_outbound_id_.fetch_add(1, std::memory_order_relaxed);
    const std::string id_str = "plug-" + std::to_string(cid);
    auto pending = std::make_shared<PendingCall>();
    {
      std::scoped_lock lk(pending_mu_);
      pending_calls_[id_str] = pending;
    }
    writeFrame({{"jsonrpc", "2.0"}, {"id", id_str}, {"method", std::string(method)}, {"params", params}});

    std::unique_lock lk(pending->mu);
    const bool finished = pending->cv.wait_for(lk, timeout, [&]() { return pending->done; });
    if (!finished) {
      std::scoped_lock plk(pending_mu_);
      pending_calls_.erase(id_str);
      throw std::runtime_error("Host RPC timed out: " + std::string(method));
    }
    if (!pending->ok) {
      throw std::runtime_error(pending->error.empty() ? ("Host RPC failed: " + std::string(method)) : pending->error);
    }
    return pending->result;
  }

  // ---- 便捷宿主动作封装 ----
  nlohmann::json hostOpenSession(std::string_view session_id) {
    return callHost("dsh/host/open_session", {{"sessionId", std::string(session_id)}});
  }

  nlohmann::json hostOpenFile(std::string_view path, size_t line = 0) {
    return callHost("dsh/host/open_file", {{"path", std::string(path)}, {"line", line}});
  }

  nlohmann::json hostSaveFile(std::string_view default_name,
                              std::string_view mime_type,
                              std::string_view content) {
    return callHost("dsh/host/save_file",
                    {{"defaultName", std::string(default_name)},
                     {"mimeType", std::string(mime_type)},
                     {"content", std::string(content)}},
                    std::chrono::seconds(300));
  }

  nlohmann::json hostShowQuickPick(const nlohmann::json& spec) {
    return callHost("dsh/host/ui/show_quick_pick", spec, std::chrono::seconds(300));
  }

  nlohmann::json hostShowFormModal(const nlohmann::json& spec) {
    return callHost("dsh/host/ui/show_form_modal", spec, std::chrono::seconds(300));
  }

  nlohmann::json hostShowConfirm(const nlohmann::json& spec) {
    return callHost("dsh/host/ui/show_confirm", spec, std::chrono::seconds(300));
  }

  nlohmann::json hostNavigatePage(std::string_view page_id) {
    return callHost("dsh/host/ui/navigate_page", {{"pageId", std::string(page_id)}});
  }

  nlohmann::json hostOpenDockTab(std::string_view kind, std::string_view title = {}) {
    return callHost("dsh/host/ui/open_dock_tab", {{"kind", std::string(kind)}, {"title", std::string(title)}});
  }

  nlohmann::json hostListWorkspaces() {
    return callHost("dsh/host/list_workspaces", nlohmann::json::object());
  }

  nlohmann::json hostAddWorkspace(std::string_view kind = "local",
                                  std::string_view target_mode_id = {},
                                  std::string_view target_group_id = {}) {
    return callHost("dsh/host/add_workspace",
                    {{"kind", std::string(kind)},
                     {"targetModeId", std::string(target_mode_id)},
                     {"targetGroupId", std::string(target_group_id)}},
                    std::chrono::seconds(300));
  }

  nlohmann::json hostCreateSession(std::string_view workspace_path) {
    return callHost("dsh/host/create_session", {{"workspacePath", std::string(workspace_path)}});
  }

  nlohmann::json hostRevealWorkspace(std::string_view path) {
    return callHost("dsh/host/reveal_workspace", {{"path", std::string(path)}});
  }

  nlohmann::json hostOpenWorkspaceInApp(std::string_view app_id, std::string_view path) {
    return callHost("dsh/host/open_workspace_in_app",
                    {{"appId", std::string(app_id)}, {"path", std::string(path)}});
  }

  nlohmann::json hostListSessions(const nlohmann::json& filter = nlohmann::json::object()) {
    return callHost("dsh/host/list_sessions", filter);
  }

  nlohmann::json hostGetActiveSession() {
    return callHost("dsh/host/get_active_session", nlohmann::json::object());
  }

  // 读取 UTF-8 环境变量（Windows 下通过 GetEnvironmentVariableW 避免 ANSI 代码页乱码）
  static std::string envString(const char* name) {
    if (!name || !*name) return {};
#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
    if (wlen <= 1) return {};
    std::wstring wname(static_cast<size_t>(wlen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname.data(), wlen);
    DWORD need = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    if (need == 0) return {};
    std::wstring wval(static_cast<size_t>(need), L'\0');
    DWORD got = GetEnvironmentVariableW(wname.c_str(), wval.data(), need);
    wval.resize(static_cast<size_t>(got));
    if (wval.empty()) return {};
    int ulen = WideCharToMultiByte(CP_UTF8, 0, wval.data(), static_cast<int>(wval.size()), nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return {};
    std::string out(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wval.data(), static_cast<int>(wval.size()), out.data(), ulen, nullptr, nullptr);
    return out;
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string{};
#endif
  }

  int run(size_t worker_count = 4) {
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    startWorkers(std::max<size_t>(2, worker_count));

    std::string line;
    while (!stop_flag_.load(std::memory_order_acquire) && std::getline(std::cin, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
      if (line.empty()) continue;

      nlohmann::json msg;
      try {
        msg = nlohmann::json::parse(line);
      } catch (...) {
        continue;
      }
      if (!msg.is_object()) continue;

      // 1) 宿主对本插件反向 RPC 请求的响应帧
      if (!msg.contains("method") && msg.contains("id")) {
        handleOutboundResponse(msg);
        continue;
      }

      const std::string method = msg.value("method", std::string{});
      const nlohmann::json params = msg.contains("params") ? msg["params"] : nlohmann::json::object();

      // 2) 通知帧（无 id）：
      // - session_event 保持在读线程顺序消费，确保 seq 单调；
      // - slot_action / host_event 派发至工作线程池，确保回调内反调 callHost 弹窗绝不阻塞读线程死锁！
      if (!msg.contains("id") || msg["id"].is_null()) {
        if (method == "notifications/dsh/slot_action" || method == "notifications/dsh/host_event") {
          enqueueWork([this, method, params]() {
            try {
              handleNotification(method, params);
            } catch (...) {
            }
          });
        } else {
          handleNotification(method, params);
        }
        continue;
      }

      // 3) 请求帧（有 id）：initialize / tools/list / dsh/shutdown 立即就地应答，其余派发到工作线程池支持全双工反向调用
      const nlohmann::json req_id = msg["id"];
      if (method == "initialize" || method == "tools/list" || method == "dsh/shutdown") {
        handleRequest(req_id, method, params);
        if (method == "dsh/shutdown") break;
      } else {
        enqueueWork([this, req_id, method, params]() { handleRequest(req_id, method, params); });
      }
    }

    stopWorkers();
    failAllPendingHostCalls();
    if (on_shutdown_) {
      try { on_shutdown_(); } catch (...) {}
    }
    return 0;
  }

private:
  struct ToolEntry {
    ToolDef def;
    ToolHandler handler;
  };

  struct PendingCall {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    nlohmann::json result;
    std::string error;
  };

  void startWorkers(size_t n) {
    workers_stop_ = false;
    workers_.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      workers_.emplace_back([this]() {
        for (;;) {
          std::function<void()> task;
          {
            std::unique_lock lk(work_mu_);
            work_cv_.wait(lk, [&]() { return workers_stop_ || !work_q_.empty(); });
            if (workers_stop_ && work_q_.empty()) return;
            task = std::move(work_q_.front());
            work_q_.pop();
          }
          if (task) task();
        }
      });
    }
  }

  void enqueueWork(std::function<void()> fn) {
    {
      std::scoped_lock lk(work_mu_);
      if (workers_stop_) return;
      work_q_.push(std::move(fn));
    }
    work_cv_.notify_one();
  }

  void stopWorkers() {
    {
      std::scoped_lock lk(work_mu_);
      workers_stop_ = true;
    }
    work_cv_.notify_all();
    for (auto& t : workers_) {
      if (t.joinable()) t.join();
    }
    workers_.clear();
  }

  void writeFrame(const nlohmann::json& obj) {
    const std::string payload = obj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    std::scoped_lock lk(out_mu_);
    std::fwrite(payload.data(), 1, payload.size(), stdout);
    std::fflush(stdout);
  }

  void sendResult(const nlohmann::json& id, const nlohmann::json& result) {
    writeFrame({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
  }

  void sendError(const nlohmann::json& id, int code, std::string_view message) {
    writeFrame({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", std::string(message)}}}});
  }

  void sendNotification(std::string_view method, const nlohmann::json& params) {
    writeFrame({{"jsonrpc", "2.0"}, {"method", std::string(method)}, {"params", params}});
  }

  void handleOutboundResponse(const nlohmann::json& msg) {
    std::string key;
    if (msg["id"].is_string()) key = msg["id"].get<std::string>();
    else key = msg["id"].dump();

    std::shared_ptr<PendingCall> pending;
    {
      std::scoped_lock lk(pending_mu_);
      auto it = pending_calls_.find(key);
      if (it == pending_calls_.end()) return;
      pending = std::move(it->second);
      pending_calls_.erase(it);
    }
    std::scoped_lock lk(pending->mu);
    if (msg.contains("error") && msg["error"].is_object()) {
      pending->ok = false;
      pending->error = msg["error"].value("message", std::string{"Host RPC error"});
    } else {
      pending->ok = true;
      pending->result = msg.contains("result") ? msg["result"] : nlohmann::json::object();
    }
    pending->done = true;
    pending->cv.notify_all();
  }

  void failAllPendingHostCalls() {
    std::unordered_map<std::string, std::shared_ptr<PendingCall>> copy;
    {
      std::scoped_lock lk(pending_mu_);
      copy.swap(pending_calls_);
    }
    for (auto& [_, p] : copy) {
      std::scoped_lock lk(p->mu);
      p->ok = false;
      p->error = "Plugin shutting down";
      p->done = true;
      p->cv.notify_all();
    }
  }

  void handleNotification(const std::string& method, const nlohmann::json& params) {
    if (method == "notifications/dsh/session_event") {
      if (on_session_event_ && params.is_object()) {
        on_session_event_(params.value("sessionId", std::string{}),
                          params.value("cwd", std::string{}),
                          params.contains("event") ? params["event"] : nlohmann::json::object());
      }
      return;
    }
    if (method == "notifications/dsh/slot_action") {
      if (on_slot_action_ && params.is_object()) {
        on_slot_action_(params.value("slot", std::string{}),
                        params.value("action", std::string{}),
                        params.contains("payload") ? params["payload"] : nlohmann::json::object());
      }
      return;
    }
    if (method == "notifications/dsh/host_event") {
      if (on_host_event_ && params.is_object()) {
        on_host_event_(params.value("topic", std::string{}),
                       params.contains("payload") ? params["payload"] : nlohmann::json::object());
      }
      return;
    }
    if (method == "notifications/dsh/config_changed") {
      if (on_config_changed_ && params.is_object()) {
        on_config_changed_(params.contains("config") ? params["config"] : nlohmann::json::object());
      }
      return;
    }
    if (method == "notifications/dsh/ui_context") {
      if (on_ui_context_ && params.is_object()) {
        on_ui_context_(params.value("theme", std::string{"light"}), params.value("lang", std::string{"zh"}));
      }
      return;
    }
  }

  void handleRequest(const nlohmann::json& id, const std::string& method, const nlohmann::json& params) {
    try {
      if (method == "initialize") {
        InitInfo info;
        if (params.is_object() && params.contains("dsh") && params["dsh"].is_object()) {
          const auto& d = params["dsh"];
          info.plugin_id = d.value("pluginId", std::string{});
          if (d.contains("config") && d["config"].is_object()) info.config = d["config"];
          if (d.contains("uiContext") && d["uiContext"].is_object()) {
            info.theme = d["uiContext"].value("theme", std::string{"light"});
            info.lang = d["uiContext"].value("lang", std::string{"zh"});
          }
        }
        if (on_init_) on_init_(info);
        sendResult(id, {
                           {"protocolVersion", "2024-11-05"},
                           {"capabilities", {{"tools", nlohmann::json::object()}, {"dshUi", true}}},
                           {"serverInfo", {{"name", name_}, {"version", version_}}},
                       });
        return;
      }

      if (method == "tools/list") {
        nlohmann::json arr = nlohmann::json::array();
        std::scoped_lock lk(reg_mu_);
        for (const auto& tname : tool_order_) {
          const auto& t = tools_.at(tname).def;
          nlohmann::json item = {
              {"name", t.name},
              {"description", t.description},
              {"inputSchema", t.input_schema.is_object() ? t.input_schema : nlohmann::json::object()},
          };
          if (t.read_only) item["annotations"] = {{"readOnlyHint", true}};
          arr.push_back(std::move(item));
        }
        sendResult(id, {{"tools", std::move(arr)}});
        return;
      }

      if (method == "tools/call") {
        const std::string tname = params.is_object() ? params.value("name", std::string{}) : std::string{};
        const nlohmann::json args = (params.is_object() && params.contains("arguments") && params["arguments"].is_object())
                                        ? params["arguments"]
                                        : nlohmann::json::object();
        ToolHandler h;
        {
          std::scoped_lock lk(reg_mu_);
          auto it = tools_.find(tname);
          if (it == tools_.end()) {
            sendError(id, -32601, "Unknown tool: " + tname);
            return;
          }
          h = it->second.handler;
        }
        const std::string text = h(args);
        sendResult(id, {{"content", nlohmann::json::array({{{"type", "text"}, {"text", text}}})}});
        return;
      }

      if (method == "dsh/ui/call") {
        const std::string umethod = params.is_object() ? params.value("method", std::string{}) : std::string{};
        const nlohmann::json uparams = (params.is_object() && params.contains("params"))
                                           ? params["params"]
                                           : nlohmann::json::object();
        UiHandler h;
        {
          std::scoped_lock lk(reg_mu_);
          auto it = ui_handlers_.find(umethod);
          if (it == ui_handlers_.end()) {
            sendError(id, -32601, "Unknown UI method: " + umethod);
            return;
          }
          h = it->second;
        }
        sendResult(id, h(uparams));
        return;
      }

      if (method == "dsh/hook/invoke") {
        const std::string hname = params.is_object() ? params.value("hook", std::string{}) : std::string{};
        const nlohmann::json hpayload = (params.is_object() && params.contains("payload"))
                                            ? params["payload"]
                                            : nlohmann::json::object();
        HookHandler h;
        {
          std::scoped_lock lk(reg_mu_);
          auto it = hook_handlers_.find(hname);
          if (it == hook_handlers_.end()) {
            sendResult(id, nlohmann::json::object());
            return;
          }
          h = it->second;
        }
        sendResult(id, h(hpayload));
        return;
      }

      if (method == "dsh/command/invoke") {
        const std::string cname = params.is_object() ? params.value("command", std::string{}) : std::string{};
        const nlohmann::json cpayload = (params.is_object() && params.contains("payload"))
                                            ? params["payload"]
                                            : nlohmann::json::object();
        CommandHandler h;
        {
          std::scoped_lock lk(reg_mu_);
          auto it = command_handlers_.find(cname);
          if (it == command_handlers_.end()) {
            sendError(id, -32601, "Unknown command: " + cname);
            return;
          }
          h = it->second;
        }
        sendResult(id, h(cpayload));
        return;
      }

      if (method == "dsh/shutdown") {
        stop_flag_.store(true, std::memory_order_release);
        sendResult(id, {{"ok", true}});
        return;
      }

      sendError(id, -32601, "Method not found: " + method);
    } catch (const std::exception& e) {
      sendError(id, -32000, e.what());
    } catch (...) {
      sendError(id, -32000, "Unhandled native plugin exception");
    }
  }

  std::string name_;
  std::string version_;

  std::mutex reg_mu_;
  std::vector<std::string> tool_order_;
  std::unordered_map<std::string, ToolEntry> tools_;
  std::unordered_map<std::string, UiHandler> ui_handlers_;
  std::unordered_map<std::string, HookHandler> hook_handlers_;
  std::unordered_map<std::string, CommandHandler> command_handlers_;

  std::function<void(const InitInfo&)> on_init_;
  std::function<void(const std::string&, const std::string&, const nlohmann::json&)> on_session_event_;
  std::function<void(const std::string&, const std::string&, const nlohmann::json&)> on_slot_action_;
  std::function<void(const std::string&, const nlohmann::json&)> on_host_event_;
  std::function<void(const nlohmann::json&)> on_config_changed_;
  std::function<void(const std::string&, const std::string&)> on_ui_context_;
  std::function<void()> on_shutdown_;

  std::mutex out_mu_;
  std::atomic<bool> stop_flag_{false};
  std::atomic<uint64_t> next_outbound_id_{1};

  std::mutex pending_mu_;
  std::unordered_map<std::string, std::shared_ptr<PendingCall>> pending_calls_;

  std::mutex work_mu_;
  std::condition_variable work_cv_;
  std::queue<std::function<void()>> work_q_;
  std::vector<std::thread> workers_;
  bool workers_stop_ = false;
};

}  // namespace dsh::sdk
