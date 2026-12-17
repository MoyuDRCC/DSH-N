#pragma once

#include "base/crypto.h"
#include "plugin/desktop/cua/cua_backend.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

constexpr uint32_t kCuaFrameMagic = 0x44435541u;  // "DCUA"
constexpr uint32_t kCuaMaxFrameBytes = 32u * 1024u * 1024u;

enum class CuaRpcFrameType : uint8_t {
  AuthChallenge = 0x00,
  Auth = 0x01,
  AuthOk = 0x02,
  RpcReq = 0x03,
  RpcResp = 0x04,
  PreviewFrame = 0x05,
  TakeoverInput = 0x06,
  StreamCtrl = 0x07,
  Ping = 0x08,
  Pong = 0x09,
  Shutdown = 0x0A,
};

enum class CuaRecvStatus : uint8_t {
  Ok = 0,
  Timeout = 1,
  ClosedOrError = 2,
};

struct CuaRpcFrame {
  CuaRpcFrameType type = CuaRpcFrameType::Ping;
  std::vector<uint8_t> payload;
};

// 二进制载荷编解码（JSON + 尾部原始二进制字节，零 Base64 膨胀）
std::vector<uint8_t> packJsonAndBlob(const nlohmann::json& j, std::span<const uint8_t> blob = {});
bool unpackJsonAndBlob(std::span<const uint8_t> payload, nlohmann::json& out_json, std::vector<uint8_t>& out_blob);

nlohmann::json serializeBackendRequest(const CuaBackendRequest& req, uint64_t req_id);
bool deserializeBackendRequest(const nlohmann::json& j, CuaBackendRequest& out_req, uint64_t& out_req_id);

std::vector<uint8_t> serializeBackendResponse(uint64_t req_id, const CuaBackendResponse& resp);
bool deserializeBackendResponse(std::span<const uint8_t> payload, uint64_t& out_req_id, CuaBackendResponse& out_resp);

nlohmann::json serializeTakeoverEvent(const CuaTakeoverEvent& ev);
bool deserializeTakeoverEvent(const nlohmann::json& j, CuaTakeoverEvent& out_ev);

nlohmann::json serializeEnvStatus(const CuaEnvStatus& st);
CuaEnvStatus deserializeEnvStatus(const nlohmann::json& j);

// 原子文件槽读写（Windows Sandbox MappedFolderTransport 零端口通道）
bool writeFileAtomic(const std::filesystem::path& target_path, std::span<const uint8_t> bytes);
bool writeJsonAtomic(const std::filesystem::path& target_path, const nlohmann::json& j);
bool readFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out);

// 强制端到端 AES-256-GCM 加密 TCP 通道（双向 Nonce+HMAC 握手、HKDF-SHA256 双向独立密钥、严格单调序号，零明文回退）
class CuaSecureTcpChannel {
public:
  CuaSecureTcpChannel() = default;
  ~CuaSecureTcpChannel();

  CuaSecureTcpChannel(const CuaSecureTcpChannel&) = delete;
  CuaSecureTcpChannel& operator=(const CuaSecureTcpChannel&) = delete;

  bool handshakeAsHost(uintptr_t sock,
                       std::string_view pairing_token,
                       std::string& out_peer_name,
                       CuaEnvStatus& out_env,
                       int timeout_ms = 3000);
  bool handshakeAsAgent(uintptr_t sock,
                        std::string_view pairing_token,
                        std::string_view host_name,
                        const CuaEnvStatus& env,
                        int timeout_ms = 5000);

  // 线程安全加密发帧：单把 send_mu_ 原子覆盖 seq++ -> AES-256-GCM -> sendAll
  bool sendFrame(CuaRpcFrameType type, std::span<const uint8_t> payload);
  // 单读线程加密收帧并校验魔数/帧类型/单调序号/GCM Tag；首字节空闲超时返回 Timeout，其余错误一律返回 ClosedOrError
  CuaRecvStatus recvFrame(CuaRpcFrame& out, int timeout_ms);
  // 停止收发并半关闭底层套接字（句柄留待析构关闭，杜绝并发句柄复用竞态）
  void close(bool send_shutdown = false);

private:
  bool sendFrameLocked(CuaRpcFrameType type, std::span<const uint8_t> payload, int timeout_ms);
  bool deriveSessionKeys(std::string_view pairing_token,
                         std::span<const uint8_t, 32> nonce_h,
                         std::span<const uint8_t, 32> nonce_a,
                         bool is_host);

  uintptr_t sock_ = ~uintptr_t{0};
  std::atomic<bool> closed_{false};
  bool established_ = false;
  std::mutex send_mu_;
  crypto::Aes256Key send_key_{};
  crypto::Aes256Key recv_key_{};
  std::array<uint8_t, 4> send_salt_{};
  std::array<uint8_t, 4> recv_salt_{};
  uint64_t send_seq_ = 0;
  uint64_t recv_seq_ = 0;
};

// WinSock2 初始化与优先真实物理局域网 IPv4 探测（自动过滤 WSL/Docker/Hyper-V/Loopback/APIPA 虚拟网卡）
bool ensureWinsockInit();
std::string detectPreferredHostIpv4();

}  // namespace dsh::plugin::cua
