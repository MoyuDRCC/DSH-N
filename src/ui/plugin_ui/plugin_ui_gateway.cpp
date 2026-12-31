#include "ui/plugin_ui/plugin_ui_gateway.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace dsh::ui {

namespace {

#if defined(_WIN32)
constexpr uintptr_t kInvalidSock = static_cast<uintptr_t>(INVALID_SOCKET);
void closeSock(uintptr_t s) noexcept {
  if (s != kInvalidSock) ::closesocket(static_cast<SOCKET>(s));
}
void setRecvTimeoutMs(uintptr_t s, int ms) noexcept {
  DWORD tv = static_cast<DWORD>(ms);
  ::setsockopt(static_cast<SOCKET>(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
}
bool sendAll(uintptr_t s, std::string_view data) noexcept {
  size_t off = 0;
  while (off < data.size()) {
    const int n = ::send(static_cast<SOCKET>(s), data.data() + off,
                         static_cast<int>(std::min<size_t>(data.size() - off, 65536u)), 0);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}
#else
constexpr uintptr_t kInvalidSock = static_cast<uintptr_t>(-1);
void closeSock(uintptr_t s) noexcept {
  if (s != kInvalidSock) ::close(static_cast<int>(s));
}
void setRecvTimeoutMs(uintptr_t s, int ms) noexcept {
  struct timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  ::setsockopt(static_cast<int>(s), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}
bool sendAll(uintptr_t s, std::string_view data) noexcept {
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::send(static_cast<int>(s), data.data() + off,
                             std::min<size_t>(data.size() - off, 65536u), MSG_NOSIGNAL);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}
#endif

std::string toLowerAscii(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

// pageUrl 使用：保留 RFC 3986 unreserved 字符，其余字节百分号编码，避免空格、?、#、% 破坏路由。
bool isUrlUnreserved(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
         c == '-' || c == '.' || c == '_' || c == '~';
}

std::string urlEncodePath(std::string_view in, bool keep_slash) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(in.size());
  for (const unsigned char c : in) {
    if (isUrlUnreserved(c) || (keep_slash && c == '/')) {
      out.push_back(static_cast<char>(c));
      continue;
    }
    out.push_back('%');
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 15]);
  }
  return out;
}

std::string urlDecode(std::string_view in) {
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      const int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(in[i]);
  }
  return out;
}

std::string colorToCss(el::Color c) {
  char buf[48]{};
  if (c.a() == 255) {
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", c.r(), c.g(), c.b());
  } else {
    std::snprintf(buf, sizeof(buf), "rgba(%u,%u,%u,%.3f)", c.r(), c.g(), c.b(),
                  static_cast<double>(c.a()) / 255.0);
  }
  return buf;
}

std::string guessMimeType(const std::filesystem::path& p) {
  const std::string ext = toLowerAscii(utf::wideToUtf8(p.extension().wstring()));
  if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
  if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
  if (ext == ".css") return "text/css; charset=utf-8";
  if (ext == ".json") return "application/json; charset=utf-8";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".webp") return "image/webp";
  if (ext == ".woff2") return "font/woff2";
  return "application/octet-stream";
}

std::optional<std::filesystem::path> resolveSafeSubpath(const std::filesystem::path& root,
                                                        std::string_view rel_u8) {
  if (rel_u8.empty() || rel_u8.find(':') != std::string_view::npos ||
      rel_u8.find('\\') != std::string_view::npos || rel_u8.find('\0') != std::string_view::npos) {
    return std::nullopt;
  }
  const std::filesystem::path rel = std::filesystem::path(utf::utf8ToWide(rel_u8)).lexically_normal();
  if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) return std::nullopt;
  for (const auto& seg : rel) {
    if (seg == L"..") return std::nullopt;
  }
  std::error_code ec;
  const auto base_c = std::filesystem::weakly_canonical(root, ec);
  if (ec) return std::nullopt;
  const auto target_c = std::filesystem::weakly_canonical(root / rel, ec);
  if (ec) return std::nullopt;
  auto bi = base_c.begin();
  auto ti = target_c.begin();
  for (; bi != base_c.end(); ++bi, ++ti) {
    if (ti == target_c.end() || *bi != *ti) return std::nullopt;
  }
  return target_c;
}

void writeHttpResponse(uintptr_t sock, int status, std::string_view status_text,
                       std::string_view content_type, std::string_view body) {
  std::ostringstream hdr;
  hdr << "HTTP/1.1 " << status << " " << status_text << "\r\n"
      << "Content-Type: " << content_type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Cache-Control: no-store\r\n"
      << "Access-Control-Allow-Origin: *\r\n"
      << "X-Content-Type-Options: nosniff\r\n"
      << "Connection: close\r\n\r\n";
  const std::string h = hdr.str();
  (void)sendAll(sock, h);
  if (!body.empty()) (void)sendAll(sock, body);
}

struct ParsedHttpReq {
  std::string method;
  std::string path;
  std::string query;
  std::unordered_map<std::string, std::string> headers;
  std::string body;
};

bool readHttpRequest(uintptr_t sock, ParsedHttpReq& out) {
  setRecvTimeoutMs(sock, 5'000);
  std::string raw;
  raw.reserve(4096);
  char chunk[4096];
  size_t hdr_end = std::string::npos;

  while (hdr_end == std::string::npos && raw.size() < 65536u) {
#if defined(_WIN32)
    const int n = ::recv(static_cast<SOCKET>(sock), chunk, sizeof(chunk), 0);
#else
    const ssize_t n = ::recv(static_cast<int>(sock), chunk, sizeof(chunk), 0);
#endif
    if (n <= 0) return false;
    raw.append(chunk, static_cast<size_t>(n));
    hdr_end = raw.find("\r\n\r\n");
  }
  if (hdr_end == std::string::npos) return false;

  std::istringstream iss(raw.substr(0, hdr_end));
  std::string req_line;
  if (!std::getline(iss, req_line)) return false;
  if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
  const size_t sp1 = req_line.find(' ');
  const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
  out.method = req_line.substr(0, sp1);
  const std::string target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  if (const size_t q = target.find('?'); q != std::string::npos) {
    out.path = target.substr(0, q);
    out.query = target.substr(q + 1);
  } else {
    out.path = target;
  }

  std::string line;
  size_t content_length = 0;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string k = toLowerAscii(trimAscii(std::string_view(line).substr(0, colon)));
    const std::string v = trimAscii(std::string_view(line).substr(colon + 1));
    if (k == "content-length") {
      content_length = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
    }
    out.headers[k] = v;
  }

  if (content_length > 16u * 1024u * 1024u) return false;
  out.body = raw.substr(hdr_end + 4);
  while (out.body.size() < content_length) {
#if defined(_WIN32)
    const int n = ::recv(static_cast<SOCKET>(sock), chunk, sizeof(chunk), 0);
#else
    const ssize_t n = ::recv(static_cast<int>(sock), chunk, sizeof(chunk), 0);
#endif
    if (n <= 0) break;
    out.body.append(chunk, static_cast<size_t>(n));
  }
  if (out.body.size() > content_length) out.body.resize(content_length);
  return true;
}

}  // namespace

PluginUiGateway::PluginUiGateway(std::shared_ptr<plugin::ExternalPluginUiRegistry> registry,
                                 std::shared_ptr<EventBus> bus)
    : registry_(std::move(registry)),
      bus_(std::move(bus)),
      nonce_(crypto::sha256Hex(crypto::randomUuidV4() + ":" + crypto::randomUuidV4())) {
  if (bus_) {
    ui_event_sub_ = bus_->subscribe<plugin::PluginUiEventNotice>([this](const plugin::PluginUiEventNotice& ev) {
      pushSseEvent(ev.plugin_id, ev.topic, ev.payload);
    });
  }
}

PluginUiGateway::~PluginUiGateway() {
  ui_event_sub_.reset();
  stop();
}

Result<std::string> PluginUiGateway::ensureStarted() {
  std::scoped_lock lk(start_mu_);
  if (running_.load(std::memory_order_acquire) && port_.load(std::memory_order_acquire) != 0) {
    return "http://127.0.0.1:" + std::to_string(port_.load(std::memory_order_acquire));
  }

#if defined(_WIN32)
  if (!wsa_ready_) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
      return Error::make(ErrorDomain::Network, "WSA_INIT_FAILED", "WSAStartup failed for PluginUiGateway");
    }
    wsa_ready_ = true;
  }
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) {
    return Error::make(ErrorDomain::Network, "SOCKET_FAILED", "Failed creating gateway listen socket");
  }
#else
  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    return Error::make(ErrorDomain::Network, "SOCKET_FAILED", "Failed creating gateway listen socket");
  }
  int reuse = 1;
  ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;

  if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(s, 32) != 0) {
    closeSock(static_cast<uintptr_t>(s));
    return Error::make(ErrorDomain::Network, "BIND_FAILED", "Failed binding 127.0.0.1 ephemeral port");
  }

  sockaddr_in bound{};
#if defined(_WIN32)
  int blen = sizeof(bound);
#else
  socklen_t blen = sizeof(bound);
#endif
  if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
    closeSock(static_cast<uintptr_t>(s));
    return Error::make(ErrorDomain::Network, "GETSOCKNAME_FAILED", "Failed reading gateway port");
  }

  gateway_stop_ = std::stop_source{};
  http_pool_ = std::make_unique<ThreadPool>(4);
  listen_sock_ = static_cast<uintptr_t>(s);
  port_.store(ntohs(bound.sin_port), std::memory_order_release);
  running_.store(true, std::memory_order_release);
  accept_thread_ = std::thread([this]() { acceptLoop(); });
  sse_poll_thread_ = std::thread([this]() { sseMonitorLoop(); });

  return "http://127.0.0.1:" + std::to_string(port_.load(std::memory_order_acquire));
}

void PluginUiGateway::stop() {
  {
    std::scoped_lock lk(start_mu_);
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    gateway_stop_.request_stop();
    closeSock(listen_sock_);
    listen_sock_ = kInvalidSock;
  }
  {
    std::vector<std::shared_ptr<SseClient>> to_close;
    {
      std::scoped_lock slk(sse_mu_);
      to_close.swap(sse_clients_);
    }
    for (auto& c : to_close) {
      if (!c) continue;
      std::scoped_lock wlk(c->write_mu);
      if (!c->closed.exchange(true, std::memory_order_acq_rel)) {
        closeSock(c->sock);
        c->sock = kInvalidSock;
      }
    }
  }
  if (accept_thread_.joinable()) accept_thread_.join();
  if (sse_poll_thread_.joinable()) sse_poll_thread_.join();
  // 先排空全部在途 HTTP 工作线程再清理 WSA，杜绝关闭后访问套接字
  http_pool_.reset();
  port_.store(0, std::memory_order_release);
#if defined(_WIN32)
  if (wsa_ready_) {
    WSACleanup();
    wsa_ready_ = false;
  }
#endif
}

void PluginUiGateway::updateUiContext(const DshPalette& pal, bool dark_theme, std::string_view language) {
  bool changed = false;
  const std::string lang(language.empty() ? std::string_view("zh") : language);
  {
    std::scoped_lock lk(ctx_mu_);
    if (dark_theme_ != dark_theme || language_ != lang) changed = true;
    pal_ = pal;
    dark_theme_ = dark_theme;
    language_ = lang;
  }
  if (changed && running_.load(std::memory_order_acquire)) {
    pushSseEvent({}, "__dsh_context", {{"theme", dark_theme ? "dark" : "light"}, {"lang", language_}});
  }
}

std::string PluginUiGateway::pageUrl(std::string_view plugin_id, std::string_view entry_rel) const {
  const uint16_t p = port_.load(std::memory_order_acquire);
  if (p == 0) return {};
  std::string entry(entry_rel.empty() ? "index.html" : entry_rel);
  while (!entry.empty() && entry.front() == '/') entry.erase(entry.begin());
  if (entry.empty()) entry = "index.html";
  // 插件 id 作为单个路径段编码；entry 保留 '/' 分隔符，逐段编码文件名中的空格 / ? / # / %。
  return "http://127.0.0.1:" + std::to_string(p) + "/plugins/" +
         urlEncodePath(plugin_id, false) + "/" + urlEncodePath(entry, true);
}

std::string PluginUiGateway::buildThemeCssLocked() const {
  std::ostringstream css;
  css << ":root {\n"
      << "  color-scheme: " << (dark_theme_ ? "dark" : "light") << ";\n"
      << "  --dsh-bg-canvas: " << colorToCss(pal_.bg_canvas) << ";\n"
      << "  --dsh-bg-surface: " << colorToCss(pal_.bg_surface) << ";\n"
      << "  --dsh-bg-sidebar: " << colorToCss(pal_.bg_sidebar) << ";\n"
      << "  --dsh-bg-subtle: " << colorToCss(pal_.bg_subtle) << ";\n"
      << "  --dsh-bg-hover: " << colorToCss(pal_.bg_hover) << ";\n"
      << "  --dsh-bg-elevated: " << colorToCss(pal_.bg_elevated) << ";\n"
      << "  --dsh-fg-primary: " << colorToCss(pal_.text_primary) << ";\n"
      << "  --dsh-fg-secondary: " << colorToCss(pal_.text_secondary) << ";\n"
      << "  --dsh-fg-muted: " << colorToCss(pal_.text_muted) << ";\n"
      << "  --dsh-text-primary: " << colorToCss(pal_.text_primary) << ";\n"
      << "  --dsh-text-secondary: " << colorToCss(pal_.text_secondary) << ";\n"
      << "  --dsh-text-muted: " << colorToCss(pal_.text_muted) << ";\n"
      << "  --dsh-border-l1: " << colorToCss(pal_.border_hairline) << ";\n"
      << "  --dsh-border-hairline: " << colorToCss(pal_.border_hairline) << ";\n"
      << "  --dsh-border-card: " << colorToCss(pal_.border_card) << ";\n"
      << "  --dsh-accent: " << colorToCss(pal_.accent) << ";\n"
      << "  --dsh-accent-soft: " << colorToCss(pal_.accent_soft) << ";\n"
      << "  --dsh-success: " << colorToCss(pal_.success) << ";\n"
      << "  --dsh-warning: " << colorToCss(pal_.warning) << ";\n"
      << "  --dsh-danger: " << colorToCss(pal_.danger) << ";\n"
      << "}\n";
  return css.str();
}

std::string PluginUiGateway::buildBridgeJs(std::string_view plugin_id) const {
  bool dark = false;
  std::string lang;
  {
    std::scoped_lock lk(ctx_mu_);
    dark = dark_theme_;
    lang = language_;
  }
  std::ostringstream js;
  js << "(function(){\n"
     << "const NONCE = " << nlohmann::json(nonce_).dump() << ";\n"
     << "const PLUGIN_ID = " << nlohmann::json(std::string(plugin_id)).dump() << ";\n"
     << "const listeners = new Map();\n"
     << "const ctx = { pluginId: PLUGIN_ID, theme: " << (dark ? "'dark'" : "'light'")
     << ", lang: " << nlohmann::json(lang).dump() << " };\n"
     << "function emit(topic, payload){\n"
     << "  if(topic === '__dsh_context' && payload){\n"
     << "    if(payload.theme) ctx.theme = payload.theme;\n"
     << "    if(payload.lang) ctx.lang = payload.lang;\n"
     << "    const link = document.getElementById('__dsh_theme_css');\n"
     << "    if(link) link.href = '/__dsh/theme.css?t=' + Date.now();\n"
     << "    document.documentElement.dataset.theme = ctx.theme;\n"
     << "    document.documentElement.lang = ctx.lang;\n"
     << "    const uiSet = listeners.get('dsh/ui_context');\n"
     << "    if(uiSet) for(const fn of uiSet){ try{ fn(payload); }catch(e){} }\n"
     << "  }\n"
     << "  const set = listeners.get(topic);\n"
     << "  if(set) for(const fn of set){ try{ fn(payload); }catch(e){} }\n"
     << "}\n"
     << "async function connectSse(){\n"
     << "  while(true){\n"
     << "    try{\n"
     << "      const res = await fetch('/__dsh/events/' + encodeURIComponent(PLUGIN_ID), { headers: { 'X-DSH-Nonce': NONCE } });\n"
     << "      if(!res.ok || !res.body) throw new Error('sse');\n"
     << "      const reader = res.body.getReader();\n"
     << "      const dec = new TextDecoder();\n"
     << "      let buf = '';\n"
     << "      while(true){\n"
     << "        const { value, done } = await reader.read();\n"
     << "        if(done) break;\n"
     << "        buf += dec.decode(value, { stream: true });\n"
     << "        let idx;\n"
     << "        while((idx = buf.indexOf('\\n\\n')) >= 0){\n"
     << "          const block = buf.slice(0, idx);\n"
     << "          buf = buf.slice(idx + 2);\n"
     << "          for(const line of block.split('\\n')){\n"
     << "            if(line.startsWith('data: ')){\n"
     << "              try{ const msg = JSON.parse(line.slice(6)); emit(msg.topic, msg.payload); }catch(e){}\n"
     << "            }\n"
     << "          }\n"
     << "        }\n"
     << "      }\n"
     << "    }catch(e){}\n"
     << "    await new Promise(r => setTimeout(r, 1500));\n"
     << "  }\n"
     << "}\n"
     << "document.documentElement.dataset.theme = ctx.theme;\n"
     << "document.documentElement.lang = ctx.lang;\n"
     << "window.dsh = {\n"
     << "  context: ctx,\n"
     << "  get pluginId(){ return ctx.pluginId; },\n"
     << "  get theme(){ return ctx.theme; },\n"
     << "  get lang(){ return ctx.lang; },\n"
     << "  async invoke(method, params){\n"
     << "    const res = await fetch('/__dsh/rpc/' + encodeURIComponent(PLUGIN_ID) + '/' + encodeURIComponent(method), {\n"
     << "      method: 'POST',\n"
     << "      headers: { 'Content-Type': 'application/json', 'X-DSH-Nonce': NONCE },\n"
     << "      body: JSON.stringify(params || {})\n"
     << "    });\n"
     << "    const data = await res.json().catch(() => ({}));\n"
     << "    if(!res.ok) throw new Error(data.error || ('HTTP ' + res.status));\n"
     << "    return data;\n"
     << "  },\n"
     << "  onEvent(topic, fn){\n"
     << "    let set = listeners.get(topic);\n"
     << "    if(!set){ set = new Set(); listeners.set(topic, set); }\n"
     << "    set.add(fn);\n"
     << "    return () => set.delete(fn);\n"
     << "  }\n"
     << "};\n"
     << "connectSse();\n"
     << "})();\n";
  return js.str();
}

void PluginUiGateway::pushSseEvent(std::string_view plugin_id_filter,
                                   std::string_view topic,
                                   const nlohmann::json& payload) {
  const std::string frame =
      "data: " + nlohmann::json{{"topic", std::string(topic)}, {"payload", payload}}.dump() + "\n\n";
  std::vector<std::shared_ptr<SseClient>> targets;
  {
    std::scoped_lock lk(sse_mu_);
    for (const auto& c : sse_clients_) {
      if (c->closed.load(std::memory_order_acquire)) continue;
      if (plugin_id_filter.empty() || c->plugin_id == plugin_id_filter) targets.push_back(c);
    }
  }
  for (const auto& c : targets) {
    std::scoped_lock wlk(c->write_mu);
    if (!c->closed.load(std::memory_order_acquire) && c->sock != kInvalidSock && !sendAll(c->sock, frame)) {
      if (!c->closed.exchange(true, std::memory_order_acq_rel)) {
        closeSock(c->sock);
        c->sock = kInvalidSock;
      }
    }
  }
}

void PluginUiGateway::sseMonitorLoop() {
  int64_t last_ping_ms = nowEpochMs();
  while (running_.load(std::memory_order_acquire)) {
    std::vector<std::shared_ptr<SseClient>> snap;
    {
      std::scoped_lock lk(sse_mu_);
      sse_clients_.erase(
          std::remove_if(sse_clients_.begin(), sse_clients_.end(),
                         [](const std::shared_ptr<SseClient>& c) {
                           return !c || c->closed.load(std::memory_order_acquire);
                         }),
          sse_clients_.end());
      snap = sse_clients_;
    }

    if (snap.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
      continue;
    }

#if defined(_WIN32)
    std::vector<WSAPOLLFD> pfds;
    std::vector<std::shared_ptr<SseClient>> active_snap;
    pfds.reserve(snap.size());
    active_snap.reserve(snap.size());
    for (const auto& c : snap) {
      uintptr_t fd = kInvalidSock;
      {
        std::scoped_lock wlk(c->write_mu);
        if (!c->closed.load(std::memory_order_acquire)) fd = c->sock;
      }
      if (fd == kInvalidSock) continue;
      WSAPOLLFD pfd{};
      pfd.fd = static_cast<SOCKET>(fd);
      pfd.events = POLLRDNORM;
      pfds.push_back(pfd);
      active_snap.push_back(c);
    }
    if (pfds.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
      continue;
    }
    const int ready = ::WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), 150);
    if (ready > 0) {
      char drain[64];
      for (size_t i = 0; i < pfds.size(); ++i) {
        if (pfds[i].revents == 0) continue;
        bool dead = (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
        if (!dead && (pfds[i].revents & POLLRDNORM)) {
          const int n = ::recv(pfds[i].fd, drain, sizeof(drain), 0);
          if (n <= 0) dead = true;
        }
        if (dead) {
          std::scoped_lock wlk(active_snap[i]->write_mu);
          if (!active_snap[i]->closed.exchange(true, std::memory_order_acq_rel)) {
            closeSock(active_snap[i]->sock);
            active_snap[i]->sock = kInvalidSock;
          }
        }
      }
    }
#else
    std::vector<pollfd> pfds;
    std::vector<std::shared_ptr<SseClient>> active_snap;
    pfds.reserve(snap.size());
    active_snap.reserve(snap.size());
    for (const auto& c : snap) {
      uintptr_t fd = kInvalidSock;
      {
        std::scoped_lock wlk(c->write_mu);
        if (!c->closed.load(std::memory_order_acquire)) fd = c->sock;
      }
      if (fd == kInvalidSock) continue;
      pollfd pfd{};
      pfd.fd = static_cast<int>(fd);
      pfd.events = POLLIN;
      pfds.push_back(pfd);
      active_snap.push_back(c);
    }
    if (pfds.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
      continue;
    }
    const int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 150);
    if (ready > 0) {
      char drain[64];
      for (size_t i = 0; i < pfds.size(); ++i) {
        if (pfds[i].revents == 0) continue;
        bool dead = (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
        if (!dead && (pfds[i].revents & POLLIN)) {
          const ssize_t n = ::recv(pfds[i].fd, drain, sizeof(drain), 0);
          if (n <= 0) dead = true;
        }
        if (dead) {
          std::scoped_lock wlk(active_snap[i]->write_mu);
          if (!active_snap[i]->closed.exchange(true, std::memory_order_acq_rel)) {
            closeSock(active_snap[i]->sock);
            active_snap[i]->sock = kInvalidSock;
          }
        }
      }
    }
#endif

    // 每 25 秒发轻量注释心跳检测半开连接
    const int64_t now_ms = nowEpochMs();
    if (now_ms - last_ping_ms >= 25'000) {
      last_ping_ms = now_ms;
      for (const auto& c : active_snap) {
        std::scoped_lock wlk(c->write_mu);
        if (!c->closed.load(std::memory_order_acquire) && c->sock != kInvalidSock &&
            !sendAll(c->sock, ": ping\n\n")) {
          if (!c->closed.exchange(true, std::memory_order_acq_rel)) {
            closeSock(c->sock);
            c->sock = kInvalidSock;
          }
        }
      }
    }
  }
}

void PluginUiGateway::acceptLoop() {
  while (running_.load(std::memory_order_acquire)) {
    sockaddr_in peer{};
#if defined(_WIN32)
    int plen = sizeof(peer);
    SOCKET cs = ::accept(static_cast<SOCKET>(listen_sock_), reinterpret_cast<sockaddr*>(&peer), &plen);
    if (cs == INVALID_SOCKET) {
      if (!running_.load(std::memory_order_acquire)) break;
      continue;
    }
    uintptr_t client = static_cast<uintptr_t>(cs);
#else
    socklen_t plen = sizeof(peer);
    int cs = ::accept(static_cast<int>(listen_sock_), reinterpret_cast<sockaddr*>(&peer), &plen);
    if (cs < 0) {
      if (!running_.load(std::memory_order_acquire)) break;
      continue;
    }
    uintptr_t client = static_cast<uintptr_t>(cs);
#endif
    if (http_pool_) {
      http_pool_->post([this, client]() { handleConnection(client); });
    } else {
      closeSock(client);
    }
  }
}

void PluginUiGateway::handleConnection(uintptr_t client_sock) {
  ParsedHttpReq req;
  if (!readHttpRequest(client_sock, req)) {
    closeSock(client_sock);
    return;
  }

  // 严格校验 Host 仅允许本地回环端口，防范 DNS Rebinding
  const std::string expected_host = "127.0.0.1:" + std::to_string(port_.load(std::memory_order_acquire));
  auto host_it = req.headers.find("host");
  if (host_it == req.headers.end() || host_it->second != expected_host) {
    writeHttpResponse(client_sock, 403, "Forbidden", "text/plain", "forbidden host");
    closeSock(client_sock);
    return;
  }

  // 1) 动态主题样式表
  if (req.method == "GET" && req.path == "/__dsh/theme.css") {
    std::string css;
    {
      std::scoped_lock lk(ctx_mu_);
      css = buildThemeCssLocked();
    }
    writeHttpResponse(client_sock, 200, "OK", "text/css; charset=utf-8", css);
    closeSock(client_sock);
    return;
  }

  // 2) 前端桥接脚本
  if (req.method == "GET" && req.path == "/__dsh/bridge.js") {
    std::string pid;
    if (const size_t pos = req.query.find("plugin="); pos != std::string::npos) {
      const size_t amp = req.query.find('&', pos + 7);
      pid = urlDecode(req.query.substr(pos + 7, amp == std::string::npos ? std::string::npos : amp - pos - 7));
    }
    writeHttpResponse(client_sock, 200, "OK", "application/javascript; charset=utf-8", buildBridgeJs(pid));
    closeSock(client_sock);
    return;
  }

  // 3) 长连接 SSE 事件流：校验通过后移交给 sseMonitorLoop 多路复用托管，HTTP 工作线程立即返回释放！
  if (req.method == "GET" && req.path.starts_with("/__dsh/events/")) {
    auto nit = req.headers.find("x-dsh-nonce");
    if (nit == req.headers.end() || nit->second != nonce_) {
      writeHttpResponse(client_sock, 401, "Unauthorized", "text/plain", "invalid nonce");
      closeSock(client_sock);
      return;
    }
    const std::string pid = urlDecode(req.path.substr(std::string_view("/__dsh/events/").size()));
    const std::string hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream; charset=utf-8\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n\r\n"
        ": connected\n\n";
    if (!sendAll(client_sock, hdr)) {
      closeSock(client_sock);
      return;
    }
    auto sc = std::make_shared<SseClient>();
    sc->plugin_id = pid;
    sc->sock = client_sock;
    {
      std::scoped_lock lk(sse_mu_);
      if (!running_.load(std::memory_order_acquire)) {
        closeSock(client_sock);
        return;
      }
      sse_clients_.push_back(std::move(sc));
    }
    return;
  }

  // 4) 统一 RPC 转发端点：关联网关与插件双取消令牌，停用/热重载时秒断在途请求
  if (req.method == "POST" && req.path.starts_with("/__dsh/rpc/")) {
    auto nit = req.headers.find("x-dsh-nonce");
    auto oit = req.headers.find("origin");
    const std::string expected_origin = "http://" + expected_host;
    if (nit == req.headers.end() || nit->second != nonce_ ||
        (oit != req.headers.end() && oit->second != expected_origin)) {
      writeHttpResponse(client_sock, 401, "Unauthorized", "application/json", R"({"error":"unauthorized"})");
      closeSock(client_sock);
      return;
    }
    const std::string rest = req.path.substr(std::string_view("/__dsh/rpc/").size());
    const size_t sl = rest.find('/');
    if (sl == std::string::npos || sl == 0 || sl + 1 >= rest.size()) {
      writeHttpResponse(client_sock, 400, "Bad Request", "application/json", R"({"error":"invalid rpc path"})");
      closeSock(client_sock);
      return;
    }
    const std::string pid = urlDecode(rest.substr(0, sl));
    const std::string method = urlDecode(rest.substr(sl + 1));
    auto entry = registry_ ? registry_->find(pid) : std::nullopt;
    if (!entry.has_value() || !entry->endpoint) {
      writeHttpResponse(client_sock, 404, "Not Found", "application/json", R"({"error":"plugin endpoint not active"})");
      closeSock(client_sock);
      return;
    }
    nlohmann::json params = nlohmann::json::object();
    if (!req.body.empty()) {
      try {
        params = nlohmann::json::parse(req.body);
      } catch (...) {
        writeHttpResponse(client_sock, 400, "Bad Request", "application/json", R"({"error":"invalid json body"})");
        closeSock(client_sock);
        return;
      }
    }

    std::stop_source req_stop;
    std::stop_callback cb_gw(gateway_stop_.get_token(), [&req_stop]() { req_stop.request_stop(); });
    std::stop_token ep_tok = entry->endpoint->runtimeStopToken();
    std::stop_callback cb_ep(ep_tok, [&req_stop]() { req_stop.request_stop(); });

    auto res = entry->endpoint->invokeUiMethod(method, params, req_stop.get_token());
    if (!res) {
      const std::string err_body = nlohmann::json{{"error", res.error().message}}.dump();
      writeHttpResponse(client_sock, 500, "Internal Server Error", "application/json; charset=utf-8", err_body);
    } else {
      writeHttpResponse(client_sock, 200, "OK", "application/json; charset=utf-8", res.value().dump());
    }
    closeSock(client_sock);
    return;
  }

  // 5) 托管外部插件静态资源：GET /plugins/<plugin_id>/<rel_path>
  if (req.method == "GET" && req.path.starts_with("/plugins/")) {
    const std::string rest = req.path.substr(std::string_view("/plugins/").size());
    const size_t sl = rest.find('/');
    if (sl == std::string::npos || sl == 0) {
      writeHttpResponse(client_sock, 404, "Not Found", "text/plain", "not found");
      closeSock(client_sock);
      return;
    }
    const std::string pid = urlDecode(rest.substr(0, sl));
    std::string rel = urlDecode(rest.substr(sl + 1));
    if (rel.empty()) rel = "index.html";

    auto entry = registry_ ? registry_->find(pid) : std::nullopt;
    if (!entry.has_value()) {
      writeHttpResponse(client_sock, 404, "Not Found", "text/plain", "plugin not active");
      closeSock(client_sock);
      return;
    }
    const std::filesystem::path web_root = entry->bundle_dir / utf::utf8ToWide(entry->web_root);
    auto file_path = resolveSafeSubpath(web_root, rel);
    std::error_code ec;
    if (!file_path.has_value() || !std::filesystem::is_regular_file(*file_path, ec)) {
      writeHttpResponse(client_sock, 404, "Not Found", "text/plain", "asset not found");
      closeSock(client_sock);
      return;
    }

    std::ifstream fin(compat::toNativeLongPath(*file_path), std::ios::binary);
    if (!fin.is_open()) {
      writeHttpResponse(client_sock, 500, "Internal Server Error", "text/plain", "read error");
      closeSock(client_sock);
      return;
    }
    std::string content((std::istreambuf_iterator<char>(fin)), std::istreambuf_iterator<char>());
    const std::string mime = guessMimeType(*file_path);

    if (mime.starts_with("text/html")) {
      // bridge.js 置入 <head> 顶部确保页面脚本启动前 window.dsh 就绪；
      // theme.css 置入 </head> 之前确保宿主亮/暗主题变量优先级高于页面内置 :root 兜底样式
      const std::string bridge_tag = "<script src=\"/__dsh/bridge.js?plugin=" + pid + "\"></script>";
      const std::string theme_tag = "<link id=\"__dsh_theme_css\" rel=\"stylesheet\" href=\"/__dsh/theme.css\">";
      std::string low = toLowerAscii(content);
      if (const size_t hp = low.find("<head>"); hp != std::string::npos) {
        content.insert(hp + 6, bridge_tag);
      } else {
        content.insert(0, bridge_tag);
      }
      low = toLowerAscii(content);
      if (const size_t hclose = low.find("</head>"); hclose != std::string::npos) {
        content.insert(hclose, theme_tag);
      } else {
        content.insert(0, theme_tag);
      }
    }
    writeHttpResponse(client_sock, 200, "OK", mime, content);
    closeSock(client_sock);
    return;
  }

  writeHttpResponse(client_sock, 404, "Not Found", "text/plain", "not found");
  closeSock(client_sock);
}

}  // namespace dsh::ui
