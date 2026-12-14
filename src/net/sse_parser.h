#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::net {

struct SseEvent {
  std::string event;  // 默认为 "message"（若流未显式指定 event: 字段）
  std::string data;
  std::string id;
  std::optional<int64_t> retry_ms;
};

// WHATWG Server-Sent Events 增量解析器：
// 正确处理跨 chunk 拆分的 \r\n / \n / \r、首字节 UTF-8 BOM、多行 data 拼接与注释心跳。
class SseParser {
public:
  using Callback = std::function<void(const SseEvent&)>;

  explicit SseParser(Callback cb) : cb_(std::move(cb)) {}

  void feed(std::string_view chunk);
  // 流结束时清理未以空行结束的残余缓冲（按 WHATWG SSE 规范不派发未终结事件）
  void finish();
  void reset();

  const std::string& lastEventId() const noexcept { return last_event_id_; }

private:
  void consumeBytes(std::string_view data);
  void processLine(std::string_view line);
  void dispatchEvent();

  Callback cb_;
  std::string bom_buf_;
  std::string line_buf_;
  std::string cur_event_;
  std::string cur_data_;
  std::string last_event_id_;
  std::optional<int64_t> cur_retry_;
  bool has_data_ = false;
  bool bom_checked_ = false;
  bool pending_cr_ = false;
};

}  // namespace dsh::net
