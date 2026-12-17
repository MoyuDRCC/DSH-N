#include "plugin/desktop/cua/cua_rpc_proto.h"

#include "base/utf.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <iphlpapi.h>
#  include <windows.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>

namespace dsh::plugin::cua {

namespace {

constexpr uint32_t kCuaHandshakeMaxBytes = 64u * 1024u;
constexpr size_t kCuaEncHeaderBytes = 17u;  // magic(4) + type(1) + plain_len(4) + seq(8)

void writeBe32(uint8_t* dst, uint32_t v) noexcept {
  dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
  dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

uint32_t readBe32(const uint8_t* src) noexcept {
  return (static_cast<uint32_t>(src[0]) << 24) | (static_cast<uint32_t>(src[1]) << 16) |
         (static_cast<uint32_t>(src[2]) << 8) | static_cast<uint32_t>(src[3]);
}

void writeBe64(uint8_t* dst, uint64_t v) noexcept {
  for (int i = 0; i < 8; ++i) {
    dst[i] = static_cast<uint8_t>((v >> (56 - i * 8)) & 0xFFu);
  }
}

uint64_t readBe64(const uint8_t* src) noexcept {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v = (v << 8) | static_cast<uint64_t>(src[i]);
  }
  return v;
}

bool isAppFrameType(uint8_t raw) noexcept {
  return raw >= static_cast<uint8_t>(CuaRpcFrameType::RpcReq) &&
         raw <= static_cast<uint8_t>(CuaRpcFrameType::Shutdown);
}

bool fromHexExact32(std::string_view hex, std::array<uint8_t, 32>& out) noexcept {
  if (hex.size() != 64u) return false;
  auto nibble = [](char c) noexcept -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < 32u; ++i) {
    const int hi = nibble(hex[i * 2]);
    const int lo = nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

crypto::AesGcmNonce makeGcmNonce(const std::array<uint8_t, 4>& salt, uint64_t seq) noexcept {
  crypto::AesGcmNonce n{};
  std::memcpy(n.data(), salt.data(), 4u);
  writeBe64(n.data() + 4u, seq);
  return n;
}

#ifdef _WIN32
// 有界可中断发送：使用 select(wfds) 100ms 切片检查 closed 标志与总超时，杜绝满发送窗下阻塞死锁
bool sendAllSocket(SOCKET s,
                   const uint8_t* data,
                   size_t len,
                   int timeout_ms = 5000,
                   const std::atomic<bool>* closed = nullptr) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
  size_t sent = 0;
  while (sent < len) {
    if (closed && closed->load(std::memory_order_acquire)) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const int wait_ms = static_cast<int>(std::clamp<int64_t>(rem_ms, 1, 100));
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(s, &wfds);
    timeval tv{};
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    const int ready = select(0, nullptr, &wfds, nullptr, &tv);
    if (ready < 0) return false;
    if (ready == 0) continue;
    if (closed && closed->load(std::memory_order_acquire)) return false;
    const int n = send(s, reinterpret_cast<const char*>(data + sent),
                       static_cast<int>(std::min<size_t>(len - sent, 64u * 1024u)), 0);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

CuaRecvStatus recvFirstChunkWithTimeout(SOCKET s,
                                        uint8_t* dst,
                                        size_t max_len,
                                        int timeout_ms,
                                        const std::atomic<bool>& closed,
                                        size_t& out_got) {
  out_got = 0;
  const bool infinite = (timeout_ms < 0);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::max(0, timeout_ms));
  for (;;) {
    if (closed.load(std::memory_order_acquire)) return CuaRecvStatus::ClosedOrError;
    int wait_ms = 100;
    if (!infinite) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) return CuaRecvStatus::Timeout;
      const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      wait_ms = static_cast<int>(std::clamp<int64_t>(rem, 1, 100));
    }
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    const int sel = select(0, &rfds, nullptr, nullptr, &tv);
    if (sel < 0) return CuaRecvStatus::ClosedOrError;
    if (sel == 0) {
      if (closed.load(std::memory_order_acquire)) return CuaRecvStatus::ClosedOrError;
      if (!infinite && std::chrono::steady_clock::now() >= deadline) return CuaRecvStatus::Timeout;
      continue;
    }
    const int n = recv(s, reinterpret_cast<char*>(dst),
                       static_cast<int>(std::min<size_t>(max_len, 64u * 1024u)), 0);
    if (n <= 0) return CuaRecvStatus::ClosedOrError;
    out_got = static_cast<size_t>(n);
    return CuaRecvStatus::Ok;
  }
}

bool recvExactUntil(SOCKET s,
                    uint8_t* dst,
                    size_t len,
                    std::chrono::steady_clock::time_point deadline,
                    const std::atomic<bool>& closed) {
  size_t got = 0;
  while (got < len) {
    if (closed.load(std::memory_order_acquire)) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return false;
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const int wait_ms = static_cast<int>(std::clamp<int64_t>(rem_ms, 1, 100));
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    const int sel = select(0, &rfds, nullptr, nullptr, &tv);
    if (sel < 0) return false;
    if (sel == 0) continue;
    const int n = recv(s, reinterpret_cast<char*>(dst + got),
                       static_cast<int>(std::min<size_t>(len - got, 64u * 1024u)), 0);
    if (n <= 0) return false;
    got += static_cast<size_t>(n);
  }
  return true;
}

bool sendHandshakeFrame(SOCKET s, CuaRpcFrameType type, std::span<const uint8_t> payload) {
  if (payload.size() > kCuaHandshakeMaxBytes) return false;
  std::vector<uint8_t> wire(9u + payload.size());
  writeBe32(wire.data(), kCuaFrameMagic);
  wire[4] = static_cast<uint8_t>(type);
  writeBe32(wire.data() + 5u, static_cast<uint32_t>(payload.size()));
  if (!payload.empty()) std::memcpy(wire.data() + 9u, payload.data(), payload.size());
  return sendAllSocket(s, wire.data(), wire.size(), 3000, nullptr);
}

bool recvHandshakeFrame(SOCKET s,
                        CuaRpcFrame& out,
                        std::chrono::steady_clock::time_point deadline,
                        const std::atomic<bool>& closed) {
  uint8_t hdr[9]{};
  if (!recvExactUntil(s, hdr, sizeof(hdr), deadline, closed)) return false;
  if (readBe32(hdr) != kCuaFrameMagic) return false;
  const uint32_t len = readBe32(hdr + 5u);
  if (len > kCuaHandshakeMaxBytes) return false;
  out.type = static_cast<CuaRpcFrameType>(hdr[4]);
  out.payload.resize(len);
  if (len > 0 && !recvExactUntil(s, out.payload.data(), len, deadline, closed)) return false;
  return true;
}

bool isVirtualAdapterLabel(std::string_view lower_text) noexcept {
  static constexpr std::string_view kVirtualHints[] = {
      "vethernet", "wsl", "hyper-v", "docker", "vmware", "virtualbox", "vbox", "loopback",
      "tailscale", "zerotier", "wireguard", "nordlynx", "tap-windows", "wintun", "bluetooth",
      "teredo", "isatap", "npcap", "virtual",
  };
  for (std::string_view hint : kVirtualHints) {
    if (lower_text.find(hint) != std::string_view::npos) return true;
  }
  return false;
}

bool isPrivateRfc1918Ipv4(uint32_t host_order_ip) noexcept {
  const uint8_t a = static_cast<uint8_t>((host_order_ip >> 24) & 0xFFu);
  const uint8_t b = static_cast<uint8_t>((host_order_ip >> 16) & 0xFFu);
  if (a == 10u) return true;
  if (a == 172u && b >= 16u && b <= 31u) return true;
  if (a == 192u && b == 168u) return true;
  return false;
}
#endif

}  // namespace

std::vector<uint8_t> packJsonAndBlob(const nlohmann::json& j, std::span<const uint8_t> blob) {
  const std::string js = j.dump();
  std::vector<uint8_t> out(4u + js.size() + blob.size());
  writeBe32(out.data(), static_cast<uint32_t>(js.size()));
  if (!js.empty()) std::memcpy(out.data() + 4u, js.data(), js.size());
  if (!blob.empty()) std::memcpy(out.data() + 4u + js.size(), blob.data(), blob.size());
  return out;
}

bool unpackJsonAndBlob(std::span<const uint8_t> payload, nlohmann::json& out_json, std::vector<uint8_t>& out_blob) {
  if (payload.size() < 4u) return false;
  const uint32_t jlen = readBe32(payload.data());
  if (4u + static_cast<size_t>(jlen) > payload.size()) return false;
  try {
    out_json = nlohmann::json::parse(payload.data() + 4u, payload.data() + 4u + jlen);
  } catch (...) {
    return false;
  }
  const size_t blen = payload.size() - 4u - jlen;
  out_blob.assign(payload.data() + 4u + jlen, payload.data() + 4u + jlen + blen);
  return true;
}

nlohmann::json serializeBackendRequest(const CuaBackendRequest& req, uint64_t req_id) {
  nlohmann::json j = {
      {"id", req_id},
      {"session_id", req.session_id},
      {"action", req.action},
      {"args", req.args},
      {"model_supports_images", req.model_supports_images},
      {"config",
       {{"allow_all_apps", req.config.allow_all_apps},
        {"blocked_apps", req.config.blocked_apps},
        {"max_elements", req.config.max_elements},
        {"max_depth", req.config.max_depth},
        {"max_click_hold_ms", req.config.max_click_hold_ms},
        {"drag_duration_ms", req.config.drag_duration_ms},
        {"drag_steps", req.config.drag_steps},
        {"timeout_ms", req.config.timeout_ms},
        {"preserve_clipboard", req.config.preserve_clipboard},
        {"block_preview", req.config.block_preview},
        {"block_animations", req.config.block_animations}}},
  };
  if (req.authorized_app) {
    j["authorized_app"] = {{"app_id", req.authorized_app->app_id},
                           {"display_name", req.authorized_app->display_name},
                           {"exe_path", req.authorized_app->exe_path},
                           {"aumid", req.authorized_app->aumid},
                           {"running", req.authorized_app->running},
                           {"window_count", req.authorized_app->window_count}};
  }
  return j;
}

bool deserializeBackendRequest(const nlohmann::json& j, CuaBackendRequest& out_req, uint64_t& out_req_id) {
  if (!j.is_object() || !j.contains("action") || !j["action"].is_string()) return false;
  try {
    out_req_id = j.value("id", uint64_t{0});
    out_req.session_id = j.value("session_id", std::string{});
    out_req.action = j.value("action", std::string{});
    out_req.args = j.contains("args") ? j["args"] : nlohmann::json::object();
    out_req.model_supports_images = j.value("model_supports_images", false);
    // 远程/沙盒代理进程内始终无条件禁用宿主机覆层与物理礼让钩子，不依赖外部是否携带 config 对象
    out_req.config.sandbox_enabled = true;
    out_req.config.yield_on_user_input = false;
    if (j.contains("config") && j["config"].is_object()) {
      const auto& c = j["config"];
      out_req.config.allow_all_apps = c.value("allow_all_apps", false);
      out_req.config.max_elements = c.value("max_elements", 2000);
      out_req.config.max_depth = c.value("max_depth", 25);
      out_req.config.max_click_hold_ms = c.value("max_click_hold_ms", 5000);
      out_req.config.drag_duration_ms = c.value("drag_duration_ms", 400);
      out_req.config.drag_steps = c.value("drag_steps", 20);
      out_req.config.timeout_ms = c.value("timeout_ms", int64_t{30'000});
      out_req.config.preserve_clipboard = c.value("preserve_clipboard", true);
      out_req.config.block_preview = c.value("block_preview", false);
      out_req.config.block_animations = c.value("block_animations", false);
      if (c.contains("blocked_apps") && c["blocked_apps"].is_array()) {
        for (const auto& b : c["blocked_apps"]) {
          if (b.is_string()) out_req.config.blocked_apps.push_back(b.get<std::string>());
        }
      }
    }
    if (j.contains("authorized_app") && j["authorized_app"].is_object()) {
      const auto& a = j["authorized_app"];
      CuaAppInfo info;
      info.app_id = a.value("app_id", std::string{});
      info.display_name = a.value("display_name", std::string{});
      info.exe_path = a.value("exe_path", std::string{});
      info.aumid = a.value("aumid", std::string{});
      info.running = a.value("running", false);
      info.window_count = a.value("window_count", 0);
      out_req.authorized_app = std::move(info);
    }
    return true;
  } catch (...) {
    return false;
  }
}

std::vector<uint8_t> serializeBackendResponse(uint64_t req_id, const CuaBackendResponse& resp) {
  nlohmann::json j = {
      {"id", req_id},
      {"ok", resp.ok},
      {"error_code", resp.error_code},
      {"error_message", resp.error_message},
      {"output", resp.output},
      {"image_media_type", resp.image_media_type},
      {"image_width", resp.image_width},
      {"image_height", resp.image_height},
      {"held_labels", resp.held_labels},
  };
  if (resp.meta) j["meta"] = *resp.meta;
  if (resp.program_value) j["program_value"] = *resp.program_value;
  return packJsonAndBlob(j, resp.image_bytes);
}

bool deserializeBackendResponse(std::span<const uint8_t> payload, uint64_t& out_req_id, CuaBackendResponse& out_resp) {
  nlohmann::json j;
  std::vector<uint8_t> blob;
  if (!unpackJsonAndBlob(payload, j, blob) || !j.is_object()) return false;
  try {
    out_req_id = j.value("id", uint64_t{0});
    out_resp.ok = j.value("ok", false);
    out_resp.error_code = j.value("error_code", std::string{});
    out_resp.error_message = j.value("error_message", std::string{});
    out_resp.output = j.value("output", std::string{});
    out_resp.image_media_type = j.value("image_media_type", std::string{});
    out_resp.image_width = j.value("image_width", 0);
    out_resp.image_height = j.value("image_height", 0);
    out_resp.image_bytes = std::move(blob);
    if (j.contains("meta") && !j["meta"].is_null()) out_resp.meta = j["meta"];
    if (j.contains("program_value") && !j["program_value"].is_null()) out_resp.program_value = j["program_value"];
    if (j.contains("held_labels") && j["held_labels"].is_array()) {
      for (const auto& h : j["held_labels"]) {
        if (h.is_string()) out_resp.held_labels.push_back(h.get<std::string>());
      }
    }
    return true;
  } catch (...) {
    return false;
  }
}

nlohmann::json serializeTakeoverEvent(const CuaTakeoverEvent& ev) {
  return {{"kind", ev.kind}, {"norm_x", ev.norm_x}, {"norm_y", ev.norm_y}, {"button", ev.button},
          {"wheel_delta", ev.wheel_delta}, {"vk", ev.vk}, {"ch", ev.ch},
          {"shift", ev.shift}, {"ctrl", ev.ctrl}, {"alt", ev.alt}};
}

bool deserializeTakeoverEvent(const nlohmann::json& j, CuaTakeoverEvent& out_ev) {
  if (!j.is_object() || !j.contains("kind") || !j["kind"].is_string()) return false;
  try {
    out_ev.kind = j.value("kind", std::string{});
    out_ev.norm_x = j.value("norm_x", 0.0);
    out_ev.norm_y = j.value("norm_y", 0.0);
    out_ev.button = j.value("button", 0);
    out_ev.wheel_delta = j.value("wheel_delta", 0);
    out_ev.vk = j.value("vk", uint32_t{0});
    out_ev.ch = j.value("ch", uint32_t{0});
    out_ev.shift = j.value("shift", false);
    out_ev.ctrl = j.value("ctrl", false);
    out_ev.alt = j.value("alt", false);
    return true;
  } catch (...) {
    return false;
  }
}

nlohmann::json serializeEnvStatus(const CuaEnvStatus& st) {
  return {{"desktop_interactive", st.desktop_interactive},
          {"wgc_available", st.wgc_available},
          {"uia_available", st.uia_available},
          {"process_elevated", st.process_elevated},
          {"virtual_w", st.virtual_w},
          {"virtual_h", st.virtual_h},
          {"monitor_count", st.monitor_count}};
}

CuaEnvStatus deserializeEnvStatus(const nlohmann::json& j) {
  CuaEnvStatus st;
  if (!j.is_object()) return st;
  try {
    st.desktop_interactive = j.value("desktop_interactive", false);
    st.wgc_available = j.value("wgc_available", false);
    st.uia_available = j.value("uia_available", false);
    st.process_elevated = j.value("process_elevated", false);
    st.virtual_w = j.value("virtual_w", 0);
    st.virtual_h = j.value("virtual_h", 0);
    st.monitor_count = j.value("monitor_count", 0);
  } catch (...) {
    return CuaEnvStatus{};
  }
  return st;
}

bool writeFileAtomic(const std::filesystem::path& target_path, std::span<const uint8_t> bytes) {
  static std::atomic<uint64_t> s_tmp_seq{1};
  std::error_code ec;
  std::filesystem::create_directories(target_path.parent_path(), ec);
  const uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
  const std::filesystem::path tmp = target_path.wstring() + L".tmp." + std::to_wstring(seq);
#else
  const std::filesystem::path tmp = target_path.string() + ".tmp." + std::to_string(seq);
#endif
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    if (!bytes.empty()) {
      ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    ofs.flush();
    if (!ofs.good()) {
      ofs.close();
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }
#ifdef _WIN32
  if (MoveFileExW(tmp.c_str(), target_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  DeleteFileW(tmp.c_str());
  return false;
#else
  std::filesystem::rename(tmp, target_path, ec);
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp, rm_ec);
    return false;
  }
  return true;
#endif
}

bool writeJsonAtomic(const std::filesystem::path& target_path, const nlohmann::json& j) {
  const std::string s = j.dump();
  return writeFileAtomic(target_path,
                         std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

bool readFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) return false;
  const std::streamsize sz = ifs.tellg();
  if (sz < 0 || static_cast<uint64_t>(sz) > kCuaMaxFrameBytes) return false;
  ifs.seekg(0, std::ios::beg);
  out.resize(static_cast<size_t>(sz));
  if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) return false;
  return true;
}

bool ensureWinsockInit() {
#ifdef _WIN32
  static std::once_flag s_once;
  static bool s_ok = false;
  std::call_once(s_once, []() {
    WSADATA wd{};
    s_ok = (WSAStartup(MAKEWORD(2, 2), &wd) == 0);
  });
  return s_ok;
#else
  return true;
#endif
}

CuaSecureTcpChannel::~CuaSecureTcpChannel() {
  close(false);
#ifdef _WIN32
  if (sock_ != static_cast<uintptr_t>(INVALID_SOCKET)) {
    closesocket(static_cast<SOCKET>(sock_));
    sock_ = static_cast<uintptr_t>(INVALID_SOCKET);
  }
#endif
  crypto::secureWipeMemory(send_key_.data(), send_key_.size());
  crypto::secureWipeMemory(recv_key_.data(), recv_key_.size());
  crypto::secureWipeMemory(send_salt_.data(), send_salt_.size());
  crypto::secureWipeMemory(recv_salt_.data(), recv_salt_.size());
}

bool CuaSecureTcpChannel::deriveSessionKeys(std::string_view pairing_token,
                                            std::span<const uint8_t, 32> nonce_h,
                                            std::span<const uint8_t, 32> nonce_a,
                                            bool is_host) {
  std::array<uint8_t, 64> salt{};
  std::memcpy(salt.data(), nonce_h.data(), 32u);
  std::memcpy(salt.data() + 32u, nonce_a.data(), 32u);

  const std::span<const uint8_t> ikm(reinterpret_cast<const uint8_t*>(pairing_token.data()), pairing_token.size());
  std::vector<uint8_t> h2a = crypto::hkdfSha256(ikm, salt, "dsh-cua-h2a", 36u);
  std::vector<uint8_t> a2h = crypto::hkdfSha256(ikm, salt, "dsh-cua-a2h", 36u);
  crypto::secureWipeMemory(salt.data(), salt.size());

  const bool ok = (h2a.size() == 36u && a2h.size() == 36u);
  if (ok) {
    const auto& tx = is_host ? h2a : a2h;
    const auto& rx = is_host ? a2h : h2a;
    std::memcpy(send_key_.data(), tx.data(), 32u);
    std::memcpy(send_salt_.data(), tx.data() + 32u, 4u);
    std::memcpy(recv_key_.data(), rx.data(), 32u);
    std::memcpy(recv_salt_.data(), rx.data() + 32u, 4u);
    send_seq_ = 0;
    recv_seq_ = 0;
    established_ = true;
  }
  if (!h2a.empty()) crypto::secureWipeMemory(h2a.data(), h2a.size());
  if (!a2h.empty()) crypto::secureWipeMemory(a2h.data(), a2h.size());
  return ok;
}

bool CuaSecureTcpChannel::handshakeAsHost(uintptr_t sock,
                                          std::string_view pairing_token,
                                          std::string& out_peer_name,
                                          CuaEnvStatus& out_env,
                                          int timeout_ms) {
#ifdef _WIN32
  if (sock_ != static_cast<uintptr_t>(INVALID_SOCKET)) {
    closesocket(static_cast<SOCKET>(sock_));
  }
  sock_ = sock;
  closed_.store(false, std::memory_order_release);
  established_ = false;
  if (sock_ == static_cast<uintptr_t>(INVALID_SOCKET) || pairing_token.size() < 16u) return false;

  const SOCKET s = static_cast<SOCKET>(sock_);
  int nodelay = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
  DWORD snd_to = 2000;
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_to), sizeof(snd_to));

  std::array<uint8_t, 32> nonce_h{};
  if (!crypto::randomBytes(nonce_h)) return false;
  const std::string nonce_h_hex = crypto::toHexLower(nonce_h);

  // 1) Host 发送 32 字节新鲜随机挑战 Nonce（配对 Token 绝不明文上网）
  const std::string chal_str = nlohmann::json{{"nonce", nonce_h_hex}}.dump();
  if (!sendHandshakeFrame(
          s, CuaRpcFrameType::AuthChallenge,
          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(chal_str.data()), chal_str.size()))) {
    return false;
  }

  // 2) 校验 Agent 双向 HMAC-SHA256 应答与 Agent 32B Nonce
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 500));
  CuaRpcFrame auth_fr;
  if (!recvHandshakeFrame(s, auth_fr, deadline, closed_) || auth_fr.type != CuaRpcFrameType::Auth) {
    return false;
  }
  std::array<uint8_t, 32> nonce_a{};
  std::string nonce_a_hex;
  try {
    const auto j = nlohmann::json::parse(auth_fr.payload.begin(), auth_fr.payload.end());
    nonce_a_hex = j.value("nonce", std::string{});
    const std::string peer_mac = j.value("mac", std::string{});
    if (!fromHexExact32(nonce_a_hex, nonce_a)) return false;
    const std::string peer_host = j.value("host_name", std::string{"RemoteWindows"});
    const CuaEnvStatus peer_env = j.contains("env") ? deserializeEnvStatus(j["env"]) : CuaEnvStatus{};
    // 将对端 host_name 与 env 规范摘要纳入 HMAC 覆盖范围，防止中间人篡改握手元数据
    const std::string auth_bind =
        "dsh-cua-auth-agent|" + nonce_h_hex + "|" + nonce_a_hex + "|" + peer_host + "|" +
        serializeEnvStatus(peer_env).dump();
    const std::string expected_mac = crypto::hmacSha256Hex(pairing_token, auth_bind);
    if (!crypto::constantTimeEquals(peer_mac, expected_mac)) return false;
    out_peer_name = peer_host;
    out_env = peer_env;
  } catch (...) {
    return false;
  }

  // 3) 回发 Host 身份 HMAC 证明并基于双方 Nonce 派生独立收发 AES-256-GCM 会话密钥
  const std::string host_mac =
      crypto::hmacSha256Hex(pairing_token, "dsh-cua-auth-host|" + nonce_h_hex + "|" + nonce_a_hex);
  const std::string ok_str = nlohmann::json{{"ok", true}, {"mac", host_mac}}.dump();
  if (!sendHandshakeFrame(
          s, CuaRpcFrameType::AuthOk,
          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(ok_str.data()), ok_str.size()))) {
    return false;
  }
  return deriveSessionKeys(pairing_token, nonce_h, nonce_a, true);
#else
  (void)sock; (void)pairing_token; (void)out_peer_name; (void)out_env; (void)timeout_ms;
  return false;
#endif
}

bool CuaSecureTcpChannel::handshakeAsAgent(uintptr_t sock,
                                           std::string_view pairing_token,
                                           std::string_view host_name,
                                           const CuaEnvStatus& env,
                                           int timeout_ms) {
#ifdef _WIN32
  if (sock_ != static_cast<uintptr_t>(INVALID_SOCKET)) {
    closesocket(static_cast<SOCKET>(sock_));
  }
  sock_ = sock;
  closed_.store(false, std::memory_order_release);
  established_ = false;
  if (sock_ == static_cast<uintptr_t>(INVALID_SOCKET) || pairing_token.size() < 16u) return false;

  const SOCKET s = static_cast<SOCKET>(sock_);
  int nodelay = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
  DWORD snd_to = 2000;
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_to), sizeof(snd_to));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 500));

  // 1) 接收宿主机新鲜挑战 Nonce
  CuaRpcFrame chal_fr;
  if (!recvHandshakeFrame(s, chal_fr, deadline, closed_) || chal_fr.type != CuaRpcFrameType::AuthChallenge) {
    return false;
  }
  std::array<uint8_t, 32> nonce_h{};
  std::string nonce_h_hex;
  try {
    const auto cj = nlohmann::json::parse(chal_fr.payload.begin(), chal_fr.payload.end());
    nonce_h_hex = cj.value("nonce", std::string{});
    if (!fromHexExact32(nonce_h_hex, nonce_h)) return false;
  } catch (...) {
    return false;
  }

  // 2) 生成 Agent 32B Nonce 并发送覆盖 host_name/env 元数据的挑战绑定 HMAC 证明
  std::array<uint8_t, 32> nonce_a{};
  if (!crypto::randomBytes(nonce_a)) return false;
  const std::string nonce_a_hex = crypto::toHexLower(nonce_a);
  const std::string hname(host_name);
  const nlohmann::json env_json = serializeEnvStatus(env);
  const std::string agent_mac = crypto::hmacSha256Hex(
      pairing_token, "dsh-cua-auth-agent|" + nonce_h_hex + "|" + nonce_a_hex + "|" + hname + "|" + env_json.dump());
  const std::string auth_str =
      nlohmann::json{{"nonce", nonce_a_hex}, {"mac", agent_mac}, {"host_name", hname}, {"env", env_json}}.dump();
  if (!sendHandshakeFrame(
          s, CuaRpcFrameType::Auth,
          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(auth_str.data()), auth_str.size()))) {
    return false;
  }

  // 3) 反向验证宿主机 AuthOk HMAC（防止假冒宿主机中间人），通过后派生双向会话密钥
  CuaRpcFrame ack_fr;
  if (!recvHandshakeFrame(s, ack_fr, deadline, closed_) || ack_fr.type != CuaRpcFrameType::AuthOk) {
    return false;
  }
  try {
    const auto aj = nlohmann::json::parse(ack_fr.payload.begin(), ack_fr.payload.end());
    if (!aj.value("ok", false)) return false;
    const std::string host_mac = aj.value("mac", std::string{});
    const std::string expected_host_mac =
        crypto::hmacSha256Hex(pairing_token, "dsh-cua-auth-host|" + nonce_h_hex + "|" + nonce_a_hex);
    if (!crypto::constantTimeEquals(host_mac, expected_host_mac)) return false;
  } catch (...) {
    return false;
  }
  return deriveSessionKeys(pairing_token, nonce_h, nonce_a, false);
#else
  (void)sock; (void)pairing_token; (void)host_name; (void)env; (void)timeout_ms;
  return false;
#endif
}

bool CuaSecureTcpChannel::sendFrameLocked(CuaRpcFrameType type,
                                          std::span<const uint8_t> payload,
                                          int timeout_ms) {
#ifdef _WIN32
  if (!established_ || closed_.load(std::memory_order_acquire) ||
      sock_ == static_cast<uintptr_t>(INVALID_SOCKET) ||
      send_seq_ == std::numeric_limits<uint64_t>::max()) {
    return false;
  }
  const uint64_t seq = send_seq_++;
  uint8_t hdr[kCuaEncHeaderBytes]{};
  writeBe32(hdr, kCuaFrameMagic);
  hdr[4] = static_cast<uint8_t>(type);
  writeBe32(hdr + 5u, static_cast<uint32_t>(payload.size()));
  writeBe64(hdr + 9u, seq);

  const crypto::AesGcmNonce nonce = makeGcmNonce(send_salt_, seq);
  std::vector<uint8_t> ciphertext;
  crypto::AesGcmTag tag{};
  if (!crypto::aes256GcmEncrypt(send_key_, nonce, hdr, payload, ciphertext, tag)) {
    closed_.store(true, std::memory_order_release);
    ::shutdown(static_cast<SOCKET>(sock_), SD_BOTH);
    return false;
  }

  std::vector<uint8_t> wire(kCuaEncHeaderBytes + ciphertext.size() + tag.size());
  std::memcpy(wire.data(), hdr, kCuaEncHeaderBytes);
  if (!ciphertext.empty()) {
    std::memcpy(wire.data() + kCuaEncHeaderBytes, ciphertext.data(), ciphertext.size());
  }
  std::memcpy(wire.data() + kCuaEncHeaderBytes + ciphertext.size(), tag.data(), tag.size());

  if (!sendAllSocket(static_cast<SOCKET>(sock_), wire.data(), wire.size(), timeout_ms, &closed_)) {
    closed_.store(true, std::memory_order_release);
    ::shutdown(static_cast<SOCKET>(sock_), SD_BOTH);
    return false;
  }
  return true;
#else
  (void)type; (void)payload; (void)timeout_ms;
  return false;
#endif
}

bool CuaSecureTcpChannel::sendFrame(CuaRpcFrameType type, std::span<const uint8_t> payload) {
#ifdef _WIN32
  if (!isAppFrameType(static_cast<uint8_t>(type)) || payload.size() > kCuaMaxFrameBytes) return false;
  std::scoped_lock lk(send_mu_);
  return sendFrameLocked(type, payload, 5000);
#else
  (void)type; (void)payload;
  return false;
#endif
}

CuaRecvStatus CuaSecureTcpChannel::recvFrame(CuaRpcFrame& out, int timeout_ms) {
#ifdef _WIN32
  if (!established_ || closed_.load(std::memory_order_acquire) ||
      sock_ == static_cast<uintptr_t>(INVALID_SOCKET) ||
      recv_seq_ == std::numeric_limits<uint64_t>::max()) {
    return CuaRecvStatus::ClosedOrError;
  }
  const SOCKET s = static_cast<SOCKET>(sock_);
  uint8_t hdr[kCuaEncHeaderBytes]{};
  size_t got = 0;
  const CuaRecvStatus first = recvFirstChunkWithTimeout(s, hdr, sizeof(hdr), timeout_ms, closed_, got);
  if (first != CuaRecvStatus::Ok) return first;

  const auto body_deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 15'000));
  if (got < sizeof(hdr) && !recvExactUntil(s, hdr + got, sizeof(hdr) - got, body_deadline, closed_)) {
    return CuaRecvStatus::ClosedOrError;
  }
  if (readBe32(hdr) != kCuaFrameMagic || !isAppFrameType(hdr[4])) {
    return CuaRecvStatus::ClosedOrError;
  }
  const uint32_t plain_len = readBe32(hdr + 5u);
  const uint64_t seq = readBe64(hdr + 9u);
  if (plain_len > kCuaMaxFrameBytes || seq != recv_seq_) {
    return CuaRecvStatus::ClosedOrError;
  }

  std::vector<uint8_t> body(static_cast<size_t>(plain_len) + 16u);
  if (!recvExactUntil(s, body.data(), body.size(), body_deadline, closed_)) {
    return CuaRecvStatus::ClosedOrError;
  }
  const std::span<const uint8_t> ct(body.data(), plain_len);
  const std::span<const uint8_t, 16> tag(body.data() + plain_len, 16u);
  const crypto::AesGcmNonce nonce = makeGcmNonce(recv_salt_, seq);
  if (!crypto::aes256GcmDecrypt(recv_key_, nonce, hdr, ct, tag, out.payload)) {
    return CuaRecvStatus::ClosedOrError;
  }

  ++recv_seq_;
  out.type = static_cast<CuaRpcFrameType>(hdr[4]);
  return CuaRecvStatus::Ok;
#else
  (void)out; (void)timeout_ms;
  return CuaRecvStatus::ClosedOrError;
#endif
}

void CuaSecureTcpChannel::close(bool send_shutdown) {
#ifdef _WIN32
  // 仅在 send_mu_ 立即可用时以 200ms 短超时发送 Shutdown，绝不因阻塞发帧线程卡死 shutdown(SD_BOTH)
  if (send_shutdown) {
    std::unique_lock lk(send_mu_, std::try_to_lock);
    if (lk.owns_lock()) {
      (void)sendFrameLocked(CuaRpcFrameType::Shutdown, {}, 200);
    }
  }
  if (!closed_.exchange(true, std::memory_order_acq_rel) &&
      sock_ != static_cast<uintptr_t>(INVALID_SOCKET)) {
    ::shutdown(static_cast<SOCKET>(sock_), SD_BOTH);
  }
#else
  (void)send_shutdown;
  closed_.store(true, std::memory_order_release);
#endif
}

std::string detectPreferredHostIpv4() {
#ifdef _WIN32
  ULONG buf_len = 16u * 1024u;
  std::vector<uint8_t> buf(buf_len);
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
  if (ret == ERROR_BUFFER_OVERFLOW && buf_len > 0 && buf_len <= 4u * 1024u * 1024u) {
    buf.resize(buf_len);
    ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                               reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
  }
  if (ret == NO_ERROR) {
    std::string best_ip;
    int best_rank = 999;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a != nullptr; a = a->Next) {
      if (a->OperStatus != IfOperStatusUp) continue;
      if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;

      const std::string friendly = toLowerAscii(utf::wideToUtf8(a->FriendlyName ? a->FriendlyName : L""));
      const std::string desc = toLowerAscii(utf::wideToUtf8(a->Description ? a->Description : L""));
      const bool is_virtual = isVirtualAdapterLabel(friendly) || isVirtualAdapterLabel(desc);
      const bool is_lan_nic = (a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211);

      for (auto* ua = a->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
        if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
        const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
        const uint32_t host_ip = ntohl(sin->sin_addr.s_addr);
        const uint8_t first_octet = static_cast<uint8_t>((host_ip >> 24) & 0xFFu);
        const uint8_t second_octet = static_cast<uint8_t>((host_ip >> 16) & 0xFFu);
        if (host_ip == 0u || first_octet == 127u || (first_octet == 169u && second_octet == 254u)) continue;

        char ip_str[INET_ADDRSTRLEN]{};
        if (!inet_ntop(AF_INET, &sin->sin_addr, ip_str, sizeof(ip_str))) continue;

        int rank = 3;
        if (!is_virtual && is_lan_nic && isPrivateRfc1918Ipv4(host_ip)) rank = 0;
        else if (!is_virtual && isPrivateRfc1918Ipv4(host_ip)) rank = 1;
        else if (!is_virtual) rank = 2;
        if (rank < best_rank) {
          best_rank = rank;
          best_ip = ip_str;
          if (best_rank == 0) break;
        }
      }
      if (best_rank == 0) break;
    }
    if (!best_ip.empty()) return best_ip;
  }
  return "127.0.0.1";
#else
  return "127.0.0.1";
#endif
}

}  // namespace dsh::plugin::cua
