#include "net/sse_parser.h"

#include <cctype>
#include <limits>

namespace dsh::net {

namespace {
// 单行与单事件 data 缓冲上限，防恶意流无限增长
constexpr size_t kMaxLineBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxEventDataBytes = 16u * 1024u * 1024u;
}  // namespace

void SseParser::feed(std::string_view chunk) {
  if (chunk.empty()) return;

  // 缓冲流起始最多 3 字节以正确剥离跨 chunk 拆分的 UTF-8 BOM (EF BB BF)
  if (!bom_checked_) {
    static constexpr unsigned char kUtf8Bom[3] = {0xEF, 0xBB, 0xBF};
    size_t i = 0;
    while (!bom_checked_ && i < chunk.size()) {
      const unsigned char b = static_cast<unsigned char>(chunk[i]);
      if (b == kUtf8Bom[bom_buf_.size()]) {
        bom_buf_.push_back(chunk[i++]);
        if (bom_buf_.size() == 3) {
          bom_buf_.clear();
          bom_checked_ = true;
        }
      } else {
        bom_checked_ = true;
        if (!bom_buf_.empty()) {
          std::string prefix = std::move(bom_buf_);
          bom_buf_.clear();
          consumeBytes(prefix);
        }
      }
    }
    if (i < chunk.size()) {
      consumeBytes(chunk.substr(i));
    }
    return;
  }

  consumeBytes(chunk);
}

void SseParser::consumeBytes(std::string_view data) {
  for (size_t i = 0; i < data.size(); ++i) {
    const char ch = data[i];
    if (pending_cr_) {
      pending_cr_ = false;
      if (ch == '\n') {
        continue;  // 吞掉跨 chunk 的 \r\n 中的 \n
      }
    }
    if (ch == '\r' || ch == '\n') {
      if (line_overflow_) {
        line_overflow_ = false;  // 丢弃超长行（不派发），内存保持有界
      } else {
        processLine(line_buf_);
      }
      line_buf_.clear();
      pending_cr_ = (ch == '\r');
    } else if (line_buf_.size() >= kMaxLineBytes) {
      line_overflow_ = true;
    } else {
      line_buf_.push_back(ch);
    }
  }
}

void SseParser::finish() {
  // 按 WHATWG SSE 规范，未以空行终结的残余事件在流中断时丢弃而不派发
  bom_buf_.clear();
  line_buf_.clear();
  cur_event_.clear();
  cur_data_.clear();
  has_data_ = false;
  line_overflow_ = false;
  event_overflow_ = false;
  pending_cr_ = false;
}

void SseParser::reset() {
  bom_buf_.clear();
  line_buf_.clear();
  cur_event_.clear();
  cur_data_.clear();
  last_event_id_.clear();
  retry_ms_.reset();
  has_data_ = false;
  line_overflow_ = false;
  event_overflow_ = false;
  bom_checked_ = false;
  pending_cr_ = false;
}

void SseParser::processLine(std::string_view line) {
  if (line.empty()) {
    dispatchEvent();
    return;
  }
  // 注释心跳行，忽略
  if (line.front() == ':') {
    return;
  }

  std::string_view field;
  std::string_view value;
  const size_t colon = line.find(':');
  if (colon == std::string_view::npos) {
    field = line;
    value = {};
  } else {
    field = line.substr(0, colon);
    value = line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') {
      value.remove_prefix(1);
    }
  }

  if (field == "data") {
    const size_t extra = (has_data_ ? 1 : 0) + value.size();
    if (cur_data_.size() + extra > kMaxEventDataBytes) {
      event_overflow_ = true;
    } else {
      if (has_data_) cur_data_.push_back('\n');
      cur_data_.append(value);
      has_data_ = true;
    }
  } else if (field == "event") {
    cur_event_.assign(value);
  } else if (field == "id") {
    // WHATWG 规范：包含 NUL 的 id 必须忽略
    if (value.find('\0') == std::string_view::npos) {
      last_event_id_.assign(value);
    }
  } else if (field == "retry") {
    if (!value.empty()) {
      bool valid = true;
      int64_t ms = 0;
      for (char c : value) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
          valid = false;
          break;
        }
        const int64_t digit = c - '0';
        if (ms > (std::numeric_limits<int64_t>::max() - digit) / 10) {
          valid = false;
          break;
        }
        ms = ms * 10 + digit;
      }
      if (valid) {
        retry_ms_ = ms;
      }
    }
  }
}

void SseParser::dispatchEvent() {
  if (!has_data_ || event_overflow_) {
    cur_event_.clear();
    cur_data_.clear();
    has_data_ = false;
    event_overflow_ = false;
    return;
  }
  SseEvent ev;
  ev.event = cur_event_.empty() ? "message" : std::move(cur_event_);
  ev.data = std::move(cur_data_);
  ev.id = last_event_id_;
  ev.retry_ms = retry_ms_;

  cur_event_.clear();
  cur_data_.clear();
  has_data_ = false;

  if (cb_) {
    cb_(ev);
  }
}

}  // namespace dsh::net
