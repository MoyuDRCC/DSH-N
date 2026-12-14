#pragma once

#include "plugin/desktop/cua/cua_backend.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

constexpr uint32_t kCuaFrameMagic = 0x44435541u;  // "DCUA"
constexpr uint32_t kCuaMaxFrameBytes = 32u * 1024u * 1024u;

enum class CuaRpcFrameType : uint8_t {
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

// WinSock2 定长帧收发（Remote/VM TcpTokenTransport）
bool ensureWinsockInit();
bool sendSocketFrame(uintptr_t sock, CuaRpcFrameType type, std::span<const uint8_t> payload);
bool recvSocketFrame(uintptr_t sock, CuaRpcFrame& out, int timeout_ms);
std::string detectPreferredHostIpv4();
bool constantTimeEquals(std::string_view a, std::string_view b) noexcept;

}  // namespace dsh::plugin::cua
