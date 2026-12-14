#include "plugin/builtins/forge_glab_hosts.h"

#include "exec/world/local_world.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>

namespace dsh::plugin {

namespace {

// 校验合法主机名（允许可选 :port，拒绝空格/路径/协议头）
bool isValidForgeHost(std::string_view host) noexcept {
  if (host.empty() || host.size() > 255) return false;
  std::string_view name = host;
  if (const size_t colon = host.find(':'); colon != std::string_view::npos) {
    name = host.substr(0, colon);
    const std::string_view port = host.substr(colon + 1);
    if (port.empty() || port.size() > 5) return false;
    for (unsigned char c : port) {
      if (!std::isdigit(c)) return false;
    }
  }
  if (name.empty() || name.front() == '.' || name.back() == '.') return false;
  size_t pos = 0;
  while (pos < name.size()) {
    const size_t dot = name.find('.', pos);
    const std::string_view label = (dot == std::string_view::npos) ? name.substr(pos) : name.substr(pos, dot - pos);
    if (label.empty() || label.front() == '-' || label.back() == '-') return false;
    for (unsigned char c : label) {
      if (!(std::isalnum(c) || c == '-')) return false;
    }
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }
  return true;
}

std::string toLowerAsciiStr(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

}  // namespace

std::vector<GlabCliHostEntry> parseGlabAuthStatusJson(std::string_view stdout_json) {
  std::vector<GlabCliHostEntry> out;
  if (stdout_json.empty()) return out;
  nlohmann::json body;
  try {
    body = nlohmann::json::parse(stdout_json);
  } catch (...) {
    return out;
  }
  if (!body.is_object() || !body.contains("hosts") || !body["hosts"].is_array()) {
    return out;
  }
  for (const auto& entry : body["hosts"]) {
    if (!entry.is_object()) continue;
    if (!entry.contains("host") || !entry["host"].is_string()) continue;
    const std::string host = entry["host"].get<std::string>();
    const std::string subfolder = entry.value("subfolder", std::string{});
    if (!subfolder.empty() || !isValidForgeHost(host)) continue;

    const std::string state = entry.value("state", std::string{});
    const std::string tok_src = entry.value("token_source", std::string{});
    GlabHostSignIn sign_in = GlabHostSignIn::Unverified;
    if (state == "success") sign_in = GlabHostSignIn::Verified;
    else if (tok_src == "none") sign_in = GlabHostSignIn::None;
    out.push_back({toLowerAsciiStr(host), sign_in});
  }
  return out;
}

std::vector<GlabCliHostEntry> probeGlabSignedInHosts(std::stop_token stop) {
  std::error_code ec;
  const auto cwd = std::filesystem::current_path(ec);
  exec::LocalWorld world(ec ? std::filesystem::path{} : cwd, agent::SandboxMode::DangerFullAccess);
  agent::ProcessRequest req;
  req.command = "glab auth status --all --output json";
  req.timeout_ms = 6000;
  req.max_output_bytes = 256u * 1024u;
  req.allow_network = true;
  auto res = world.runCommand(req, stop);
  if (!res) return {};
  // glab 在任意主机校验失败时返回非零退出码，但仍会在 stdout 输出完整 JSON 报告
  return parseGlabAuthStatusJson(res.value().stdout_text);
}

std::vector<std::string> mergeAdmittedGlabHosts(
    const std::vector<std::string>& previously_admitted,
    const std::vector<GlabCliHostEntry>& reported) {
  std::set<std::string> kept(previously_admitted.begin(), previously_admitted.end());
  std::set<std::string> next_set;
  for (const auto& entry : reported) {
    if (entry.sign_in == GlabHostSignIn::Verified ||
        (entry.sign_in == GlabHostSignIn::Unverified && kept.contains(entry.host))) {
      next_set.insert(entry.host);
    }
  }
  return std::vector<std::string>(next_set.begin(), next_set.end());
}

std::optional<ParsedRemoteRepo> parseGitRemoteOrigin(
    std::string_view raw_url,
    const std::vector<std::string>& admitted_glab_hosts) {
  std::string url(raw_url);
  while (!url.empty() && std::isspace(static_cast<unsigned char>(url.front()))) url.erase(url.begin());
  while (!url.empty() && std::isspace(static_cast<unsigned char>(url.back()))) url.pop_back();
  if (url.empty()) return std::nullopt;

  std::string host;
  std::string path;
  if (const size_t scheme = url.find("://"); scheme != std::string::npos) {
    const std::string_view after = std::string_view(url).substr(scheme + 3);
    const size_t slash = after.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    std::string_view authority = after.substr(0, slash);
    if (const size_t at = authority.rfind('@'); at != std::string_view::npos) authority = authority.substr(at + 1);
    if (const size_t colon = authority.find(':'); colon != std::string_view::npos) authority = authority.substr(0, colon);
    host = toLowerAsciiStr(authority);
    path = std::string(after.substr(slash + 1));
  } else if (const size_t colon = url.find(':'); colon != std::string::npos) {
    std::string_view left = std::string_view(url).substr(0, colon);
    if (const size_t at = left.rfind('@'); at != std::string_view::npos) left = left.substr(at + 1);
    host = toLowerAsciiStr(left);
    path = url.substr(colon + 1);
  } else {
    return std::nullopt;
  }

  while (!path.empty() && path.front() == '/') path.erase(path.begin());
  while (!path.empty() && path.back() == '/') path.pop_back();
  if (path.size() > 4 && path.ends_with(".git")) path.resize(path.size() - 4);
  if (host.empty() || path.find('/') == std::string::npos) return std::nullopt;

  ParsedRemoteRepo out;
  out.host = std::move(host);
  out.slug = std::move(path);
  const bool known_glab = std::any_of(admitted_glab_hosts.begin(), admitted_glab_hosts.end(),
                                      [&](const std::string& h) {
                                        const size_t cp = h.find(':');
                                        const std::string base_h = (cp == std::string::npos) ? h : h.substr(0, cp);
                                        return base_h == out.host;
                                      });
  out.forge_kind = (known_glab || out.host.find("gitlab") != std::string::npos) ? "gitlab" : "github";
  return out;
}

std::optional<ParsedChangeRequestUrl> parseChangeRequestUrl(std::string_view raw_url) {
  std::string u(raw_url);
  while (!u.empty() && std::isspace(static_cast<unsigned char>(u.front()))) u.erase(u.begin());
  while (!u.empty() && std::isspace(static_cast<unsigned char>(u.back()))) u.pop_back();
  if (!(u.starts_with("https://") || u.starts_with("http://"))) return std::nullopt;
  if (const size_t q = u.find_first_of("?#"); q != std::string::npos) u.resize(q);
  while (!u.empty() && u.back() == '/') u.pop_back();
  const size_t scheme_end = u.find("://");
  const std::string_view after = std::string_view(u).substr(scheme_end + 3);
  const size_t slash = after.find('/');
  if (slash == std::string_view::npos) return std::nullopt;
  const std::string host = toLowerAsciiStr(after.substr(0, slash));
  const std::string_view rest = after.substr(slash + 1);

  if (const size_t mr_pos = rest.find("/-/merge_requests/"); mr_pos != std::string_view::npos) {
    const std::string_view slug = rest.substr(0, mr_pos);
    std::string_view num_sv = rest.substr(mr_pos + 18);
    if (const size_t ns = num_sv.find('/'); ns != std::string_view::npos) num_sv = num_sv.substr(0, ns);
    if (!slug.empty() && !num_sv.empty() &&
        std::all_of(num_sv.begin(), num_sv.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
      return ParsedChangeRequestUrl{"gitlab", host, std::string(slug), std::atoi(std::string(num_sv).c_str()), u};
    }
  }
  if (const size_t pr_pos = rest.find("/pull/"); pr_pos != std::string_view::npos) {
    const std::string_view slug = rest.substr(0, pr_pos);
    std::string_view num_sv = rest.substr(pr_pos + 6);
    if (const size_t ns = num_sv.find('/'); ns != std::string_view::npos) num_sv = num_sv.substr(0, ns);
    if (!slug.empty() && !num_sv.empty() &&
        std::all_of(num_sv.begin(), num_sv.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
      return ParsedChangeRequestUrl{"github", host, std::string(slug), std::atoi(std::string(num_sv).c_str()), u};
    }
  }
  return std::nullopt;
}

}  // namespace dsh::plugin
