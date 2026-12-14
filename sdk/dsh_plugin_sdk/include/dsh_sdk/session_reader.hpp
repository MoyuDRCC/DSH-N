#pragma once

#include <nlohmann/json.hpp>
#include <zstd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace dsh::sdk {

struct SessionFileSummary {
  std::filesystem::path log_path;
  uint64_t file_size = 0;
  std::string id;
  std::string cwd;
  std::string origin;
  std::string parent_session;
  int64_t created_at_ms = 0;
};

// 流式解压读取单个 .jsonl.zstd（支持 DSH-N 追加写产生的多帧 Zstd 流）或明文 .jsonl 文件
inline bool readSessionLogLines(const std::filesystem::path& path,
                                const std::function<bool(const nlohmann::json&)>& on_json) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return false;

  auto emitLine = [&](std::string& line) -> bool {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.empty()) return true;
    try {
      auto j = nlohmann::json::parse(line);
      if (j.is_object()) return on_json(j);
    } catch (...) {
    }
    return true;
  };

  if (path.extension() == ".jsonl") {
    std::string line;
    while (std::getline(in, line)) {
      if (!emitLine(line)) return true;
    }
    return true;
  }

  ZSTD_DCtx* dctx = ZSTD_createDCtx();
  if (!dctx) return false;

  std::vector<char> in_buf(ZSTD_DStreamInSize());
  std::vector<char> out_buf(ZSTD_DStreamOutSize());
  std::string pending;
  bool keep_going = true;

  while (keep_going && in) {
    in.read(in_buf.data(), static_cast<std::streamsize>(in_buf.size()));
    const size_t nread = static_cast<size_t>(in.gcount());
    if (nread == 0) break;

    ZSTD_inBuffer input{in_buf.data(), nread, 0};
    while (keep_going && input.pos < input.size) {
      ZSTD_outBuffer output{out_buf.data(), out_buf.size(), 0};
      const size_t ret = ZSTD_decompressStream(dctx, &output, &input);
      if (ZSTD_isError(ret)) {
        ZSTD_freeDCtx(dctx);
        return false;
      }
      if (output.pos > 0) {
        pending.append(out_buf.data(), output.pos);
        size_t pos = 0;
        while (keep_going) {
          const size_t nl = pending.find('\n', pos);
          if (nl == std::string::npos) break;
          std::string line = pending.substr(pos, nl - pos);
          pos = nl + 1;
          keep_going = emitLine(line);
        }
        if (pos > 0) pending.erase(0, pos);
      }
      if (ret == 0) {
        // 多帧 Zstd 流：当前帧完成后复位上下文继续解压后续追加帧
        ZSTD_DCtx_reset(dctx, ZSTD_reset_session_only);
      }
    }
  }
  if (keep_going && !pending.empty()) {
    (void)emitLine(pending);
  }
  ZSTD_freeDCtx(dctx);
  return true;
}

// 仅解压首帧（单行 session Header）快速提取会话元信息
inline std::optional<SessionFileSummary> readSessionHeader(const std::filesystem::path& path) {
  std::error_code ec;
  const uint64_t fsize = std::filesystem::file_size(path, ec);
  if (ec || fsize == 0) return std::nullopt;

  std::optional<SessionFileSummary> res;
  readSessionLogLines(path, [&](const nlohmann::json& j) -> bool {
    if (j.value("type", std::string{}) == "session") {
      SessionFileSummary s;
      s.log_path = path;
      s.file_size = fsize;
      s.id = j.value("id", std::string{});
      if (j.contains("cwd") && j["cwd"].is_string()) s.cwd = j["cwd"].get<std::string>();
      if (j.contains("origin") && j["origin"].is_string()) s.origin = j["origin"].get<std::string>();
      if (j.contains("parentSession") && j["parentSession"].is_string()) {
        s.parent_session = j["parentSession"].get<std::string>();
      }
      s.created_at_ms = j.value("createdAt", int64_t{0});
      if (!s.id.empty()) res = std::move(s);
    }
    return false;
  });
  return res;
}

// 遍历 $DSH_HOME/sessions 目录发现全部本地会话日志文件
inline std::vector<SessionFileSummary> discoverSessions(const std::filesystem::path& dsh_home) {
  std::vector<SessionFileSummary> out;
  const auto root = dsh_home / "sessions";
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec)) return out;

  for (auto it = std::filesystem::recursive_directory_iterator(
           root, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != std::filesystem::recursive_directory_iterator();
       it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    const std::string fname = it->path().filename().string();
    if (fname != "session.v4.jsonl.zstd" && fname != "session.v3.jsonl.zstd" && fname != "session.jsonl") {
      continue;
    }
    if (auto hdr = readSessionHeader(it->path())) {
      out.push_back(std::move(*hdr));
    }
  }
  return out;
}

}  // namespace dsh::sdk
