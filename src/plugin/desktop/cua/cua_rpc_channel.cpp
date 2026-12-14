#include "plugin/desktop/cua/cua_rpc_proto.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#endif

#include <algorithm>
#include <cstring>
#include <fstream>
#include <mutex>

namespace dsh::plugin::cua {

namespace {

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

#ifdef _WIN32
bool sendAllSocket(SOCKET s, const uint8_t* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    const int n = send(s, reinterpret_cast<const char*>(data + sent),
                       static_cast<int>(std::min<size_t>(len - sent, 64u * 1024u)), 0);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool recvAllSocket(SOCKET s, uint8_t* dst, size_t len, int timeout_ms) {
  size_t got = 0;
  while (got < len) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int sel = select(0, &rfds, nullptr, nullptr, timeout_ms >= 0 ? &tv : nullptr);
    if (sel <= 0) return false;
    const int n = recv(s, reinterpret_cast<char*>(dst + got),
                       static_cast<int>(std::min<size_t>(len - got, 64u * 1024u)), 0);
    if (n <= 0) return false;
    got += static_cast<size_t>(n);
  }
  return true;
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
  out_req_id = j.value("id", uint64_t{0});
  out_req.session_id = j.value("session_id", std::string{});
  out_req.action = j.value("action", std::string{});
  out_req.args = j.contains("args") ? j["args"] : nlohmann::json::object();
  out_req.model_supports_images = j.value("model_supports_images", false);
  if (j.contains("config") && j["config"].is_object()) {
    const auto& c = j["config"];
    out_req.config.allow_all_apps = c.value("allow_all_apps", false);
    out_req.config.max_elements = c.value("max_elements", 400);
    out_req.config.max_depth = c.value("max_depth", 12);
    out_req.config.max_click_hold_ms = c.value("max_click_hold_ms", 5000);
    out_req.config.drag_duration_ms = c.value("drag_duration_ms", 400);
    out_req.config.drag_steps = c.value("drag_steps", 20);
    out_req.config.timeout_ms = c.value("timeout_ms", int64_t{30'000});
    out_req.config.preserve_clipboard = c.value("preserve_clipboard", true);
    out_req.config.block_preview = c.value("block_preview", false);
    out_req.config.block_animations = c.value("block_animations", false);
    out_req.config.sandbox_enabled = true;       // 远程/沙盒代理进程内不创建宿主机覆层窗口
    out_req.config.yield_on_user_input = false;  // 隔离沙盒内不挂物理礼让钩子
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
}

nlohmann::json serializeTakeoverEvent(const CuaTakeoverEvent& ev) {
  return {{"kind", ev.kind}, {"norm_x", ev.norm_x}, {"norm_y", ev.norm_y}, {"button", ev.button},
          {"wheel_delta", ev.wheel_delta}, {"vk", ev.vk}, {"ch", ev.ch},
          {"shift", ev.shift}, {"ctrl", ev.ctrl}, {"alt", ev.alt}};
}

bool deserializeTakeoverEvent(const nlohmann::json& j, CuaTakeoverEvent& out_ev) {
  if (!j.is_object() || !j.contains("kind")) return false;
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
  st.desktop_interactive = j.value("desktop_interactive", false);
  st.wgc_available = j.value("wgc_available", false);
  st.uia_available = j.value("uia_available", false);
  st.process_elevated = j.value("process_elevated", false);
  st.virtual_w = j.value("virtual_w", 0);
  st.virtual_h = j.value("virtual_h", 0);
  st.monitor_count = j.value("monitor_count", 0);
  return st;
}

bool writeFileAtomic(const std::filesystem::path& target_path, std::span<const uint8_t> bytes) {
  std::error_code ec;
  std::filesystem::create_directories(target_path.parent_path(), ec);
  const std::filesystem::path tmp = target_path.wstring() + L".tmp";
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    if (!bytes.empty()) {
      ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    ofs.flush();
    if (!ofs.good()) return false;
  }
#ifdef _WIN32
  if (MoveFileExW(tmp.c_str(), target_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return true;
  }
  DeleteFileW(tmp.c_str());
  return false;
#else
  std::filesystem::rename(tmp, target_path, ec);
  return !ec;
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

bool sendSocketFrame(uintptr_t sock, CuaRpcFrameType type, std::span<const uint8_t> payload) {
#ifdef _WIN32
  if (sock == static_cast<uintptr_t>(INVALID_SOCKET) || payload.size() > kCuaMaxFrameBytes) return false;
  uint8_t hdr[9]{};
  writeBe32(hdr, kCuaFrameMagic);
  hdr[4] = static_cast<uint8_t>(type);
  writeBe32(hdr + 5, static_cast<uint32_t>(payload.size()));
  const SOCKET s = static_cast<SOCKET>(sock);
  if (!sendAllSocket(s, hdr, sizeof(hdr))) return false;
  return payload.empty() ? true : sendAllSocket(s, payload.data(), payload.size());
#else
  (void)sock; (void)type; (void)payload;
  return false;
#endif
}

bool recvSocketFrame(uintptr_t sock, CuaRpcFrame& out, int timeout_ms) {
#ifdef _WIN32
  if (sock == static_cast<uintptr_t>(INVALID_SOCKET)) return false;
  uint8_t hdr[9]{};
  const SOCKET s = static_cast<SOCKET>(sock);
  if (!recvAllSocket(s, hdr, sizeof(hdr), timeout_ms)) return false;
  if (readBe32(hdr) != kCuaFrameMagic) return false;
  const uint32_t len = readBe32(hdr + 5);
  if (len > kCuaMaxFrameBytes) return false;
  out.type = static_cast<CuaRpcFrameType>(hdr[4]);
  out.payload.resize(len);
  if (len > 0 && !recvAllSocket(s, out.payload.data(), len, std::max(timeout_ms, 5000))) return false;
  return true;
#else
  (void)sock; (void)out; (void)timeout_ms;
  return false;
#endif
}

std::string detectPreferredHostIpv4() {
#ifdef _WIN32
  if (!ensureWinsockInit()) return "127.0.0.1";
  char host[256]{};
  if (gethostname(host, sizeof(host) - 1) != 0) return "127.0.0.1";
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return "127.0.0.1";
  std::string chosen = "127.0.0.1";
  for (addrinfo* p = res; p; p = p->ai_next) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
    char ip[INET_ADDRSTRLEN]{};
    if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) {
      const std::string s(ip);
      if (!s.starts_with("127.") && !s.starts_with("169.254.")) {
        chosen = s;
        break;
      }
    }
  }
  freeaddrinfo(res);
  return chosen;
#else
  return "127.0.0.1";
#endif
}

bool constantTimeEquals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

}  // namespace dsh::plugin::cua
