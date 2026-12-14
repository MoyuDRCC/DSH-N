#include "account/deepseek_chat_export.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <thread>

namespace dsh::account {

namespace {

enum class ExportRequestReply : uint8_t { Created, Exists, NoChatUser };

enum class ExportTaskStatus : uint8_t {
  Queued,
  Running,
  Finished,
  Failed,
  None,
  Expired,
  NoChatUser,
};

struct ExportTaskRead {
  ExportTaskStatus status = ExportTaskStatus::None;
  std::string download_url;
  int64_t exported_at_ms = 0;
};

bool isTokenStillActive(DeepSeekAccountService& account, std::string_view expected_token) {
  auto cur = account.resolveAccountToken();
  return cur && cur.value().has_value() && cur.value()->expose() == expected_token;
}

Result<nlohmann::json> callChatHistoryEndpoint(
    DeepSeekAccountService& account,
    const std::shared_ptr<net::IHttpTransport>& transport,
    std::string_view path,
    std::string_view token,
    std::string_view ui_locale,
    std::stop_token stop) {
  if (!isTokenStillActive(account, token)) {
    return Error::make(ErrorDomain::Credential, "SIGNED_OUT", "DeepSeek account signed out or changed during export");
  }
  net::HttpRequest req;
  req.method = "GET";
  req.url = account.platformOrigin() + std::string(path);
  req.allow_redirects = false;
  req.connect_timeout_ms = 15'000;
  req.idle_timeout_ms = 30'000;
  req.headers = clientIdentityHeaders(true);
  req.headers.emplace_back("accept", "application/json");
  req.headers.emplace_back("x-client-locale", ui_locale.empty() ? "zh-CN" : std::string(ui_locale));
  req.headers.emplace_back("authorization", "Bearer " + std::string(token));

  auto res = transport->sendBuffered(req, stop, 2u * 1024u * 1024u);
  if (!res) return res.error();
  const auto& [meta, body] = res.value();
  if (DeepSeekAccountService::isTokenUnauthorizedResponse(meta.status_code, body)) {
    account.invalidateIfTokenMatches(token);
    return Error::make(ErrorDomain::Credential, "SIGNED_OUT", "DeepSeek account session expired");
  }
  if (meta.status_code < 200 || meta.status_code >= 300) {
    return Error::make(ErrorDomain::Network, "ACCOUNT_REQUEST_FAILED",
                       "DeepSeek account API returned HTTP " + std::to_string(meta.status_code));
  }
  try {
    auto j = nlohmann::json::parse(body);
    if (!j.is_object()) {
      return Error::make(ErrorDomain::Format, "ACCOUNT_REQUEST_FAILED", "Unexpected JSON response");
    }
    return j;
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Format, "ACCOUNT_REQUEST_FAILED",
                       std::string("Invalid account API JSON: ") + e.what());
  }
}

int readBizCode(const nlohmann::json& env) {
  if (env.contains("data") && env["data"].is_object() && env["data"].contains("biz_code") &&
      env["data"]["biz_code"].is_number_integer()) {
    return env["data"]["biz_code"].get<int>();
  }
  if (env.contains("biz_code") && env["biz_code"].is_number_integer()) {
    return env["biz_code"].get<int>();
  }
  return -1;
}

const nlohmann::json* readBizData(const nlohmann::json& env) {
  if (env.contains("data") && env["data"].is_object() &&
      env["data"].contains("biz_data") && env["data"]["biz_data"].is_object()) {
    return &env["data"]["biz_data"];
  }
  if (env.contains("biz_data") && env["biz_data"].is_object()) {
    return &env["biz_data"];
  }
  return nullptr;
}

Result<ExportRequestReply> requestExportTask(
    DeepSeekAccountService& account,
    const std::shared_ptr<net::IHttpTransport>& transport,
    std::string_view token,
    std::string_view ui_locale,
    std::stop_token stop) {
  auto env = callChatHistoryEndpoint(account, transport, "/api/v0/chat_history/export", token, ui_locale, stop);
  if (!env) return env.error();
  const int code = readBizCode(env.value());
  if (code == 0) return ExportRequestReply::Created;
  if (code == 1) return ExportRequestReply::NoChatUser;
  if (code == 2) return ExportRequestReply::Exists;
  return Error::make(ErrorDomain::Network, "ACCOUNT_REQUEST_FAILED",
                     "Unexpected chat_history/export biz_code: " + std::to_string(code));
}

Result<ExportTaskRead> readExportTask(
    DeepSeekAccountService& account,
    const std::shared_ptr<net::IHttpTransport>& transport,
    std::string_view token,
    std::string_view ui_locale,
    std::stop_token stop) {
  auto env = callChatHistoryEndpoint(account, transport, "/api/v0/chat_history/download", token, ui_locale, stop);
  if (!env) return env.error();
  const int code = readBizCode(env.value());
  if (code == 1) return ExportTaskRead{ExportTaskStatus::NoChatUser, {}, 0};
  if (code == 2) return ExportTaskRead{ExportTaskStatus::None, {}, 0};
  if (code == 3) return ExportTaskRead{ExportTaskStatus::Expired, {}, 0};
  if (code != 0) {
    return Error::make(ErrorDomain::Network, "ACCOUNT_REQUEST_FAILED",
                       "Unexpected chat_history/download biz_code: " + std::to_string(code));
  }
  const nlohmann::json* bd = readBizData(env.value());
  if (!bd) {
    return Error::make(ErrorDomain::Format, "ACCOUNT_REQUEST_FAILED", "Missing biz_data in download status");
  }
  const std::string st = bd->value("status", std::string{});
  if (st == "INIT") return ExportTaskRead{ExportTaskStatus::Queued, {}, 0};
  if (st == "PENDING") return ExportTaskRead{ExportTaskStatus::Running, {}, 0};
  if (st == "FAILED") return ExportTaskRead{ExportTaskStatus::Failed, {}, 0};
  if (st == "FINISHED") {
    const std::string url = bd->value("history_download_url", std::string{});
    const int64_t exported_sec = bd->value("exported_at", int64_t{0});
    if (!url.starts_with("https://")) {
      return Error::make(ErrorDomain::Format, "DOWNLOAD_FAILED", "Signed export URL must use HTTPS");
    }
    return ExportTaskRead{ExportTaskStatus::Finished, url, exported_sec * 1000};
  }
  return Error::make(ErrorDomain::Format, "ACCOUNT_REQUEST_FAILED", "Unknown export task status: " + st);
}

// 签名下载链接不得携带账号认证头，流式直写临时文件并严守 max_bytes 上限
Result<std::filesystem::path> streamSignedExportZip(
    const std::shared_ptr<net::IHttpTransport>& transport,
    const std::string& signed_url,
    const ChatExportRequestOptions& opts,
    std::stop_token stop) {
  std::error_code ec;
  const auto stage_dir = opts.staging_dir.empty()
                             ? (compat::resolveDshHome() / "cache" / "deepseek-chat-import")
                             : opts.staging_dir;
  std::filesystem::create_directories(compat::toNativeLongPath(stage_dir), ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "STAGING_FAILED", "Cannot create staging directory: " + ec.message());
  }
  const auto out_path = stage_dir / ("export-" + crypto::randomUuidV4() + ".zip");
  std::ofstream fout(compat::toNativeLongPath(out_path), std::ios::binary | std::ios::trunc);
  if (!fout.is_open()) {
    return Error::make(ErrorDomain::Io, "STAGING_FAILED", "Cannot open staging ZIP file");
  }

  auto cleanup = [&]() {
    if (fout.is_open()) fout.close();
    std::error_code rm_ec;
    std::filesystem::remove(compat::toNativeLongPath(out_path), rm_ec);
  };

  net::HttpRequest req;
  req.method = "GET";
  req.url = signed_url;
  req.allow_redirects = true;
  req.max_redirects = 5;
  req.connect_timeout_ms = 20'000;
  req.idle_timeout_ms = 60'000;

  uint64_t received = 0;
  int64_t declared_total = -1;
  bool too_large = false;
  bool write_failed = false;

  // 在正文首块到达前提前解析 Content-Length，确保下载全过程能展示真实百分比进度
  req.on_headers = [&](const net::HttpResponseMeta& hdr_meta) {
    const std::string cl = hdr_meta.headerValue("content-length");
    if (!cl.empty()) {
      char* end = nullptr;
      const long long parsed_cl = std::strtoll(cl.c_str(), &end, 10);
      if (end && *end == '\0' && parsed_cl >= 0) {
        declared_total = parsed_cl;
        if (opts.on_download_progress) opts.on_download_progress(0, declared_total);
      }
    }
  };

  if (opts.on_stage) opts.on_stage(ChatExportStage::Downloading);
  auto meta = transport->sendStream(
      req,
      [&](std::string_view chunk) -> bool {
        if (stop.stop_requested()) return false;
        if (received + chunk.size() > opts.max_bytes) {
          too_large = true;
          return false;
        }
        if (!chunk.empty()) {
          fout.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
          if (!fout) {
            write_failed = true;
            return false;
          }
          received += chunk.size();
          if (opts.on_download_progress) {
            opts.on_download_progress(received, declared_total);
          }
        }
        return true;
      },
      stop);

  fout.close();
  if (stop.stop_requested()) {
    cleanup();
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Chat export download cancelled");
  }
  if (too_large) {
    cleanup();
    return Error::make(ErrorDomain::Format, "TOO_LARGE", "Account export archive exceeds size limit");
  }
  if (write_failed) {
    cleanup();
    return Error::make(ErrorDomain::Io, "STAGING_FAILED", "Failed writing staged export archive");
  }
  if (!meta) {
    cleanup();
    return meta.error();
  }
  if (meta.value().status_code < 200 || meta.value().status_code >= 300) {
    cleanup();
    return Error::make(ErrorDomain::Network, "DOWNLOAD_FAILED",
                       "Export download returned HTTP " + std::to_string(meta.value().status_code));
  }
  const std::string cl = meta.value().headerValue("content-length");
  if (!cl.empty()) {
    char* end = nullptr;
    const long long parsed_cl = std::strtoll(cl.c_str(), &end, 10);
    if (end && *end == '\0' && parsed_cl >= 0) declared_total = parsed_cl;
  }
  if (opts.on_download_progress) {
    opts.on_download_progress(received, declared_total);
  }
  return out_path;
}

bool sleepWithStop(int64_t ms, std::stop_token stop) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (stop.stop_requested()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return !stop.stop_requested();
}

}  // namespace

Result<DownloadedChatExport> downloadDeepSeekAccountChatExport(
    DeepSeekAccountService& account,
    const std::shared_ptr<net::IHttpTransport>& transport,
    const ChatExportRequestOptions& opts,
    std::stop_token stop) {
  if (!transport) {
    return Error::make(ErrorDomain::Internal, "NO_TRANSPORT", "HTTP transport unavailable");
  }
  auto tok_res = account.resolveAccountToken();
  if (!tok_res || !tok_res.value().has_value() || tok_res.value()->empty()) {
    return Error::make(ErrorDomain::Credential, "SIGNED_OUT", "No DeepSeek account is signed in");
  }
  const std::string bound_token(tok_res.value()->expose());

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(opts.wait_timeout_ms);
  if (opts.on_stage) opts.on_stage(ChatExportStage::Requesting);
  auto req_reply = requestExportTask(account, transport, bound_token, opts.ui_locale, stop);
  if (!req_reply) return req_reply.error();
  ExportRequestReply requested = req_reply.value();
  bool requested_again = false;

  while (true) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Chat export cancelled");
    }
    if (requested == ExportRequestReply::NoChatUser) {
      return Error::make(ErrorDomain::Credential, "NO_CHAT_ACCOUNT", "This account has no DeepSeek chat history");
    }
    auto task_res = readExportTask(account, transport, bound_token, opts.ui_locale, stop);
    if (!task_res) return task_res.error();
    const auto& task = task_res.value();

    if (task.status == ExportTaskStatus::Finished) {
      auto zip_path = streamSignedExportZip(transport, task.download_url, opts, stop);
      if (!zip_path) return zip_path.error();
      return DownloadedChatExport{
          std::move(zip_path.value()),
          task.exported_at_ms,
          requested == ExportRequestReply::Exists,
      };
    }
    if (task.status == ExportTaskStatus::NoChatUser) {
      return Error::make(ErrorDomain::Credential, "NO_CHAT_ACCOUNT", "This account has no DeepSeek chat history");
    }
    if (task.status == ExportTaskStatus::Failed || task.status == ExportTaskStatus::None ||
        task.status == ExportTaskStatus::Expired) {
      if (requested_again) {
        return Error::make(ErrorDomain::Network, "EXPORT_FAILED", "Server export task failed or expired");
      }
      requested_again = true;
      auto retry_req = requestExportTask(account, transport, bound_token, opts.ui_locale, stop);
      if (!retry_req) return retry_req.error();
      requested = retry_req.value();
      continue;
    }

    if (opts.on_stage) opts.on_stage(ChatExportStage::Waiting);
    if (std::chrono::steady_clock::now() + std::chrono::milliseconds(opts.poll_interval_ms) > deadline) {
      return Error::make(ErrorDomain::Network, "EXPORT_TIMEOUT", "Timed out waiting for chat history export");
    }
    if (!sleepWithStop(opts.poll_interval_ms, stop)) {
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Chat export cancelled");
    }
  }
}

}  // namespace dsh::account
