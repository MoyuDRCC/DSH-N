#include "base/crypto.h"
#include "base/event_bus.h"
#include "base/log.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "base/utf.h"
#include "net/sse_parser.h"
#include "net/url.h"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n';     \
      ++g_failures;                                                                         \
    }                                                                                       \
  } while (0)

void testResultAndSecret() {
  dsh::Result<int> ok(42);
  CHECK(ok.ok());
  CHECK(ok.value() == 42);
  CHECK(ok.valueOr(0) == 42);

  dsh::Result<int> err(dsh::Error::make(dsh::ErrorDomain::Network, "TIMEOUT", "timed out", true));
  CHECK(!err.ok());
  CHECK(err.error().code == "TIMEOUT");
  CHECK(err.error().retryable);
  CHECK(err.valueOr(-1) == -1);

  dsh::Result<void> void_ok = dsh::Result<void>::success();
  CHECK(void_ok.ok());

  dsh::SecretString sec("sk-test-secret-1234567890");
  CHECK(!sec.empty());
  CHECK(sec.expose() == "sk-test-secret-1234567890");
  dsh::SecretString moved(std::move(sec));
  CHECK(sec.empty());
  CHECK(moved.expose() == "sk-test-secret-1234567890");
  moved.clear();
  CHECK(moved.empty());
}

void testUtfAndIncrementalBuffer() {
  // ASCII + CJK + 4-byte Emoji (surrogate pair in UTF-16)
  const std::string sample = "Hello \xE4\xB8\x96\xE7\x95\x8C \xF0\x9F\x9A\x80!";
  const std::u16string u16 = dsh::utf::utf8ToUtf16(sample);
  CHECK(u16.size() == 12);  // "Hello "(6) + "世界"(2) + " "(1) + rocket(2 surrogate) + "!"(1)
  CHECK(dsh::utf::utf16ToUtf8(u16) == sample);

  const std::wstring wide = dsh::utf::utf8ToWide(sample);
  CHECK(dsh::utf::wideToUtf8(wide) == sample);

  // 逐字节切分多字节 UTF-8 喂给增量缓冲，验证无乱码且与全量转码完全一致
  dsh::utf::IncrementalWStringBuffer inc;
  for (size_t i = 0; i < sample.size(); ++i) {
    inc.appendUtf8(std::string_view(sample.data() + i, 1));
  }
  inc.finish();
  CHECK(inc.pendingBytes() == 0);
  CHECK(inc.wide() == wide);

  // 验证 UTF-8 码点边界安全截断（不会切断 3 字节中文或 4 字节 Emoji）
  const std::string cjk_emoji = "\xE4\xBD\xA0\xE5\xA5\xBD\xF0\x9F\x9A\x80\xE4\xB8\x96\xE7\x95\x8C";  // "你好🚀世界" (3+3+4+3+3=16 bytes)
  CHECK(dsh::utf::capUtf8Prefix(cjk_emoji, 16) == cjk_emoji);
  CHECK(dsh::utf::capUtf8Prefix(cjk_emoji, 5) == "\xE4\xBD\xA0");  // 切在“好”中间 -> 回退到“你”(3 bytes)
  CHECK(dsh::utf::capUtf8Prefix(cjk_emoji, 9) == "\xE4\xBD\xA0\xE5\xA5\xBD");  // 切在🚀(6..9)中间 -> 回退到“你好”(6 bytes)
  CHECK(dsh::utf::capUtf8Prefix(cjk_emoji, 10) == "\xE4\xBD\xA0\xE5\xA5\xBD\xF0\x9F\x9A\x80");
  CHECK(dsh::utf::truncateUtf8Safe(cjk_emoji, 9, "...") == "\xE4\xBD\xA0\xE5\xA5\xBD...");
  CHECK(dsh::utf::truncateUtf8Safe("short", 10, "...") == "short");
}

void testCrypto() {
  // NIST FIPS 180-4 标准测试向量
  CHECK(dsh::crypto::sha256Hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(dsh::crypto::sha256Hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

  const std::string uuid1 = dsh::crypto::randomUuidV4();
  const std::string uuid2 = dsh::crypto::randomUuidV4();
  CHECK(uuid1.size() == 36);
  CHECK(uuid1[8] == '-' && uuid1[13] == '-' && uuid1[18] == '-' && uuid1[23] == '-');
  CHECK(uuid1[14] == '4');  // UUID v4
  CHECK(uuid1 != uuid2);
}

void testEventBus() {
  dsh::EventBus bus;
  struct Ping { int v; };
  int sum = 0;
  {
    auto sub1 = bus.subscribe<Ping>([&](const Ping& p) { sum += p.v; });
    auto sub2 = bus.subscribe<Ping>([&](const Ping& p) { sum += p.v * 10; });
    bus.publish(Ping{3});
    CHECK(sum == 33);
  }
  // RAII 退订生效
  bus.publish(Ping{5});
  CHECK(sum == 33);

  // Waterfall 拦截器链与短路测试
  struct ToolCtx {
    std::string name;
    bool blocked = false;
    std::vector<std::string> trace;
  };
  auto mw1 = bus.intercept<ToolCtx>([](ToolCtx& c, const std::function<void()>& next) {
    c.trace.push_back("mw1-before");
    if (c.name == "forbidden") {
      c.blocked = true;
      return;  // 短路
    }
    next();
    c.trace.push_back("mw1-after");
  });
  auto mw2 = bus.intercept<ToolCtx>([](ToolCtx& c, const std::function<void()>& next) {
    c.trace.push_back("mw2");
    next();
  });

  ToolCtx ok_ctx{"read_file", false, {}};
  bus.runWaterfall(ok_ctx, [](ToolCtx& c) { c.trace.push_back("exec"); });
  CHECK(!ok_ctx.blocked);
  CHECK(ok_ctx.trace.size() == 4);
  CHECK(ok_ctx.trace[0] == "mw1-before" && ok_ctx.trace[1] == "mw2" &&
        ok_ctx.trace[2] == "exec" && ok_ctx.trace[3] == "mw1-after");

  ToolCtx bad_ctx{"forbidden", false, {}};
  bus.runWaterfall(bad_ctx, [](ToolCtx& c) { c.trace.push_back("exec"); });
  CHECK(bad_ctx.blocked);
  CHECK(bad_ctx.trace.size() == 1);
}

void testLogRedaction() {
  const std::string raw =
      "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.secret\n"
      "x-api-key: sk-ant-1234567890abcdef\n"
      "fallback key sk-1234567890abcdef and dsk-abcdef1234567890 ok";
  const std::string red = dsh::log::redactSecrets(raw);
  CHECK(red.find("eyJhbGci") == std::string::npos);
  CHECK(red.find("1234567890abcdef") == std::string::npos);
  CHECK(red.find("abcdef1234567890") == std::string::npos);
  CHECK(red.find("[REDACTED]") != std::string::npos);
}

void testThreadPoolAndStrand() {
  dsh::ThreadPool pool(4);
  auto strand = dsh::SerialStrand::create(pool);
  std::vector<int> order;
  constexpr int N = 200;
  for (int i = 0; i < N; ++i) {
    strand->post([&, i]() { order.push_back(i); });
  }
  auto done = pool.submit([]() { return true; });
  CHECK(done.get());
  pool.shutdown();

  CHECK(order.size() == static_cast<size_t>(N));
  for (int i = 0; i < N; ++i) {
    if (order[static_cast<size_t>(i)] != i) {
      CHECK(false);
      break;
    }
  }
}

void testUrlAndSsrfGuard() {
  auto u1 = dsh::net::parseHttpUrl("https://api.deepseek.com/v1/messages?foo=bar#frag");
  CHECK(u1.ok());
  CHECK(u1.value().is_https);
  CHECK(u1.value().host == "api.deepseek.com");
  CHECK(u1.value().port == 443);
  CHECK(u1.value().path_and_query == "/v1/messages?foo=bar");

  auto u2 = dsh::net::parseHttpUrl("http://[::1]:8080/health");
  CHECK(u2.ok());
  CHECK(!u2.value().is_https);
  CHECK(u2.value().host == "::1");
  CHECK(u2.value().port == 8080);

  CHECK(!dsh::net::parseHttpUrl("file:///etc/passwd").ok());
  CHECK(!dsh::net::parseHttpUrl("https://user:pass@example.com/").ok());

  // 公网 IP 放行
  CHECK(dsh::net::isPublicIpLiteral("8.8.8.8"));
  CHECK(dsh::net::isPublicIpLiteral("1.1.1.1"));
  CHECK(dsh::net::isPublicIpLiteral("2606:4700:4700::1111"));

  // 内网 / 环回 / 云元数据 / IPv4-mapped 绕过全部阻断
  CHECK(!dsh::net::isPublicIpLiteral("127.0.0.1"));
  CHECK(!dsh::net::isPublicIpLiteral("10.0.0.1"));
  CHECK(!dsh::net::isPublicIpLiteral("172.16.5.1"));
  CHECK(!dsh::net::isPublicIpLiteral("192.168.1.1"));
  CHECK(!dsh::net::isPublicIpLiteral("100.64.0.1"));
  CHECK(!dsh::net::isPublicIpLiteral("169.254.169.254"));
  CHECK(!dsh::net::isPublicIpLiteral("0.0.0.0"));
  CHECK(!dsh::net::isPublicIpLiteral("::1"));
  CHECK(!dsh::net::isPublicIpLiteral("fe80::1"));
  CHECK(!dsh::net::isPublicIpLiteral("fc00::1"));
  CHECK(!dsh::net::isPublicIpLiteral("::ffff:127.0.0.1"));
  CHECK(!dsh::net::isPublicIpLiteral("::ffff:169.254.169.254"));
  CHECK(!dsh::net::isPublicIpLiteral("64:ff9b::10.0.0.1"));

  auto blocked = dsh::net::resolveHost("169.254.169.254", 80, true);
  CHECK(!blocked.ok());
  CHECK(blocked.error().code == "SSRF_BLOCKED");
}

void testSseParser() {
  std::vector<dsh::net::SseEvent> events;
  dsh::net::SseParser parser([&](const dsh::net::SseEvent& ev) { events.push_back(ev); });

  // 含 UTF-8 BOM、注释心跳、自定义 event、跨 chunk \r\n、多行 data 拼接
  const std::string stream =
      "\xEF\xBB\xBF"
      ": keep-alive\r\n"
      "event: content_block_delta\r\n"
      "id: evt-1\r\n"
      "retry: 1500\r\n"
      "data: line1\r\n"
      "data: line2\r\n\r\n"
      "data: [DONE]\n\n";

  // 每次喂 3 字节测试跨边界切分
  for (size_t i = 0; i < stream.size(); i += 3) {
    parser.feed(std::string_view(stream.data() + i, std::min<size_t>(3, stream.size() - i)));
  }
  parser.finish();

  CHECK(events.size() == 2);
  if (events.size() == 2) {
    CHECK(events[0].event == "content_block_delta");
    CHECK(events[0].id == "evt-1");
    CHECK(events[0].retry_ms.has_value() && *events[0].retry_ms == 1500);
    CHECK(events[0].data == "line1\nline2");

    CHECK(events[1].event == "message");
    CHECK(events[1].id == "evt-1");
    CHECK(events[1].data == "[DONE]");
  }
}

}  // namespace

int main() {
  testResultAndSecret();
  testUtfAndIncrementalBuffer();
  testCrypto();
  testEventBus();
  testLogRedaction();
  testThreadPoolAndStrand();
  testUrlAndSsrfGuard();
  testSseParser();

  if (g_failures == 0) {
    std::cout << "[PASS] All dsh_base & dsh_net M0 tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
