#include "exec/ptc/ptc_ipc_channel.h"
#include "exec/ptc/ptc_ipc_protocol.h"
#include "exec/ptc/worker/ptc_worker_session.h"

#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace {

using dsh::exec::FramedPipe;
namespace wire = dsh::exec::ptcwire;

// 单次运行取消控制块：每次运行新建实例，杜绝迟到的上一次 cancel 误杀下一次运行
struct ActiveRunSlot {
  std::shared_ptr<std::stop_source> stop_src = std::make_shared<std::stop_source>();
  std::string cancel_detail;
};

struct Mailbox {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<nlohmann::json> pending_runs;
  std::unordered_map<uint64_t, std::vector<dsh::agent::PtcSubCallOutcome>> tool_results;
  uint64_t expected_call_id = 0;
  std::string active_run_id;
  std::shared_ptr<ActiveRunSlot> active_run;
  bool busy = false;
  bool closed = false;
  bool shutdown = false;

  void latchStopLocked() {
    if (active_run && active_run->stop_src) active_run->stop_src->request_stop();
  }
};

std::vector<dsh::agent::PtcSubCallOutcome> failedOutcomes(
    const std::vector<dsh::agent::PtcSubCallSpec>& specs, const std::string& why) {
  std::vector<dsh::agent::PtcSubCallOutcome> out;
  out.reserve(specs.size());
  for (const auto& s : specs) {
    out.push_back({false, s.tool_name, why, nullptr, std::nullopt});
  }
  return out;
}

// worker 内桥接代理：inspect/print 立即发事件帧，工具调用按波次发给宿主并阻塞等待 toolResult（由输入线程唤醒）
class WorkerIpcBridge final : public dsh::agent::IPtcHostBridge {
public:
  WorkerIpcBridge(FramedPipe& pipe, Mailbox& box, std::string run_id, std::shared_ptr<ActiveRunSlot> slot)
      : pipe_(pipe), box_(box), run_id_(std::move(run_id)), slot_(std::move(slot)) {}

  dsh::agent::PtcSubCallOutcome invokeOne(const dsh::agent::PtcSubCallSpec& spec) override {
    auto batch = invokeParallel({spec});
    return batch.empty() ? dsh::agent::PtcSubCallOutcome{false, spec.tool_name, "Empty subcall batch", nullptr, std::nullopt}
                         : std::move(batch.front());
  }

  std::vector<dsh::agent::PtcSubCallOutcome> invokeParallel(
      const std::vector<dsh::agent::PtcSubCallSpec>& specs) override {
    if (specs.empty()) return {};
    const uint64_t call_id = ++next_call_id_;
    {
      std::scoped_lock lk(box_.mu);
      if (box_.closed || slot_->stop_src->stop_requested()) {
        return failedOutcomes(specs, abortReasonLocked());
      }
      box_.expected_call_id = call_id;
    }

    std::string write_err;
    if (!pipe_.writeMessage(wire::makeToolBatchMessage(run_id_, call_id, specs), &write_err)) {
      {
        std::scoped_lock lk(box_.mu);
        box_.closed = true;
        box_.expected_call_id = 0;
        box_.cv.notify_all();
      }
      return failedOutcomes(specs, "ABORTED: PTC control channel closed");
    }

    std::unique_lock lk(box_.mu);
    box_.cv.wait(lk, [&]() {
      return box_.tool_results.contains(call_id) || box_.closed || slot_->stop_src->stop_requested();
    });
    const auto it = box_.tool_results.find(call_id);
    std::vector<dsh::agent::PtcSubCallOutcome> out;
    if (it != box_.tool_results.end()) {
      out = std::move(it->second);
      box_.tool_results.erase(it);
    }
    if (box_.expected_call_id == call_id) box_.expected_call_id = 0;
    if (out.empty() && !specs.empty() && (box_.closed || slot_->stop_src->stop_requested())) {
      out = failedOutcomes(specs, abortReasonLocked());
    }
    return out;
  }

  void recordInspectText(std::string_view text) override {
    if (!slot_->stop_src->stop_requested()) (void)pipe_.writeMessage(wire::makeEventText("inspectText", text));
  }

  void recordInspectImage(std::string_view hash, std::string_view media_type) override {
    if (!slot_->stop_src->stop_requested()) {
      (void)pipe_.writeMessage(wire::makeEventImage(hash, media_type));
    }
  }

  void recordPrintOutput(std::string_view text) override {
    if (!slot_->stop_src->stop_requested()) (void)pipe_.writeMessage(wire::makeEventText("print", text));
  }

  std::string abortReason() const override {
    std::scoped_lock lk(box_.mu);
    return abortReasonLocked();
  }

  int64_t maxSubCalls() const noexcept override { return std::numeric_limits<int64_t>::max(); }

private:
  std::string abortReasonLocked() const {
    if (!slot_->cancel_detail.empty()) return slot_->cancel_detail;
    if (box_.closed) return "ABORTED: PTC control channel closed";
    if (slot_->stop_src->stop_requested()) return "ABORTED: tool call aborted";
    return {};
  }

  FramedPipe& pipe_;
  Mailbox& box_;
  std::string run_id_;
  std::shared_ptr<ActiveRunSlot> slot_;
  uint64_t next_call_id_ = 0;
};

void inputThreadMain(FramedPipe& pipe, Mailbox& box) {
  for (;;) {
    nlohmann::json msg;
    if (pipe.readMessage(msg) != FramedPipe::ReadResult::Ok) {
      {
        std::scoped_lock lk(box.mu);
        box.closed = true;
        box.latchStopLocked();
      }
      box.cv.notify_all();
      return;
    }
    const std::string type = wire::strOr(msg, "type");
    if (type == "toolResult") {
      const uint64_t call_id = wire::uintOr(msg, "callId");
      std::vector<dsh::agent::PtcSubCallOutcome> outcomes;
      bool valid = false;
      if (msg.contains("outcomes") && msg.at("outcomes").is_array()) {
        const auto& arr = msg.at("outcomes");
        valid = true;
        outcomes.reserve(arr.size());
        for (const auto& item : arr) {
          dsh::agent::PtcSubCallOutcome o;
          if (!wire::outcomeFromJson(item, o)) { valid = false; break; }
          outcomes.push_back(std::move(o));
        }
      }
      bool bad_proto = false;
      {
        std::scoped_lock lk(box.mu);
        if (!valid || call_id == 0 || box.expected_call_id != call_id) {
          bad_proto = true;
          box.closed = true;
          box.latchStopLocked();
        } else {
          box.tool_results[call_id] = std::move(outcomes);
        }
      }
      box.cv.notify_all();
      if (bad_proto) return;
    } else if (type == "cancel") {
      const std::string run_id = wire::strOr(msg, "runId");
      std::string detail = wire::strOr(msg, "detail");
      const std::string code = wire::strOr(msg, "code");
      if (detail.empty()) detail = code.empty() ? "ABORTED: tool call aborted" : code;
      {
        std::scoped_lock lk(box.mu);
        if (box.active_run && box.active_run_id == run_id) {
          if (box.active_run->cancel_detail.empty()) box.active_run->cancel_detail = std::move(detail);
          box.latchStopLocked();
        }
      }
      box.cv.notify_all();
    } else if (type == "shutdown") {
      {
        std::scoped_lock lk(box.mu);
        box.shutdown = true;
        if (box.active_run && box.active_run->cancel_detail.empty()) {
          box.active_run->cancel_detail = "ABORTED: tool call aborted";
        }
        box.latchStopLocked();
      }
      box.cv.notify_all();
      return;
    } else if (type == "run") {
      bool overlap = false;
      {
        std::scoped_lock lk(box.mu);
        if (box.busy || box.closed || box.shutdown || !box.pending_runs.empty()) {
          overlap = true;
          box.closed = true;
          box.latchStopLocked();
        } else {
          box.pending_runs.push_back(std::move(msg));
        }
      }
      box.cv.notify_all();
      if (overlap) return;
    } else {
      // 未识别的帧类型视为协议故障，拒绝继续执行未受信指令
      {
        std::scoped_lock lk(box.mu);
        box.closed = true;
        box.latchStopLocked();
      }
      box.cv.notify_all();
      return;
    }
  }
}

dsh::agent::PtcProgramRequest parseProgramRequest(const nlohmann::json& msg) {
  dsh::agent::PtcProgramRequest req;
  req.code = wire::strOr(msg, "code");
  req.timeout_ms = std::max<int64_t>(1, wire::intOr(msg, "timeoutMs", 120000));
  if (msg.contains("facadeBootstraps") && msg.at("facadeBootstraps").is_array()) {
    for (const auto& pair : msg.at("facadeBootstraps")) {
      if (pair.is_array() && pair.size() == 2 && pair.at(0).is_string() && pair.at(1).is_string()) {
        req.facade_bootstraps.emplace_back(pair.at(0).get<std::string>(), pair.at(1).get<std::string>());
      }
    }
  }
  if (msg.contains("hostModules") && msg.at("hostModules").is_array()) {
    for (const auto& mod : msg.at("hostModules")) {
      if (!mod.is_object()) continue;
      dsh::agent::PtcHostModule m;
      m.specifier = wire::strOr(mod, "specifier");
      m.source = wire::strOr(mod, "source");
      if (!m.specifier.empty() && !m.source.empty()) req.host_modules.push_back(std::move(m));
    }
  }
  return req;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 4 || std::string(argv[1]) != "--ptc-ipc") return 2;
  const auto raw_rd = std::strtoull(argv[2], nullptr, 10);
  const auto raw_wr = std::strtoull(argv[3], nullptr, 10);
#ifdef _WIN32
  auto rd = reinterpret_cast<dsh::exec::NativePipeHandle>(static_cast<uintptr_t>(raw_rd));
  auto wr = reinterpret_cast<dsh::exec::NativePipeHandle>(static_cast<uintptr_t>(raw_wr));
#else
  auto rd = static_cast<dsh::exec::NativePipeHandle>(raw_rd);
  auto wr = static_cast<dsh::exec::NativePipeHandle>(raw_wr);
#endif
  if (rd == dsh::exec::kInvalidPipeHandle || wr == dsh::exec::kInvalidPipeHandle) return 2;

  FramedPipe pipe(rd, wr);
  nlohmann::json init_msg;
  if (pipe.readMessage(init_msg) != FramedPipe::ReadResult::Ok) return 3;

  const bool init_valid = wire::strOr(init_msg, "type") == "init" &&
                         wire::intOr(init_msg, "v", 0) == wire::kProtocolVersion;
  const std::string temp_dir = wire::strOr(init_msg, "tempDir");
  std::error_code fs_ec;
  if (!init_valid || temp_dir.empty() || !std::filesystem::is_directory(temp_dir, fs_ec)) {
    (void)pipe.writeMessage(wire::makeInitAck(false, "Invalid PTC worker init or protocol version"));
    return 4;
  }
  std::filesystem::current_path(temp_dir, fs_ec);
  if (fs_ec || !pipe.writeMessage(wire::makeInitAck(true))) return 5;

  Mailbox box;
  std::thread input_thread([&]() { inputThreadMain(pipe, box); });

  {
    auto engine = std::make_unique<dsh::exec::PtcWorkerSessionEngine>();
    for (;;) {
      nlohmann::json run_msg;
      {
        std::unique_lock lk(box.mu);
        box.cv.wait(lk, [&]() {
          return !box.pending_runs.empty() || box.closed || box.shutdown;
        });
        if (box.closed || box.shutdown) break;
        run_msg = std::move(box.pending_runs.front());
        box.pending_runs.pop_front();
        box.busy = true;
      }

      const std::string run_id = wire::strOr(run_msg, "runId");
      auto slot = std::make_shared<ActiveRunSlot>();
      {
        std::scoped_lock lk(box.mu);
        box.active_run = slot;
        box.active_run_id = run_id;
      }

      auto req = parseProgramRequest(run_msg);
      WorkerIpcBridge bridge(pipe, box, run_id, slot);
      dsh::exec::WorkerRunStateInfo st_info;
      const auto res = engine->run(req, bridge, slot->stop_src->get_token(), st_info);

      {
        std::scoped_lock lk(box.mu);
        box.active_run.reset();
        box.active_run_id.clear();
        box.busy = false;
        box.expected_call_id = 0;
      }
      const auto out = wire::makeRunResultMessage(run_id, res.ok, res.error_code, res.error_detail,
                                                  st_info.has_state, st_info.state_lost,
                                                  st_info.vm_heap_bytes);
      const bool sent = pipe.writeMessage(out);
      {
        std::scoped_lock lk(box.mu);
        if (!sent) box.closed = true;
        if (box.closed || box.shutdown) break;
      }
    }
  }

  box.cv.notify_all();
  if (input_thread.joinable()) input_thread.join();
  pipe.closeWrite();
  return 0;
}