#include "plugin/builtins/forge_gitlab_client.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/world/local_world.h"
#include "llm/types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <vector>

namespace dsh::plugin {

namespace {

constexpr size_t kGitLabDiffsApiMaxBytes = 4u * 1024u * 1024u;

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

// 严格校验 GitLab 讨论线程 ID（仅允许 ASCII 字母、数字、下划线与连字符，防止路径/查询注入）
bool isValidGitLabDiscussionId(std::string_view cid) noexcept {
  if (cid.empty()) return false;
  for (unsigned char c : cid) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                    (c >= 'a' && c <= 'z') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

std::string normalizeConfiguredHost(std::string_view raw) {
  std::string h = forgeLowerAscii(forgeTrimAscii(raw));
  if (const size_t scheme = h.find("://"); scheme != std::string::npos) h = h.substr(scheme + 3);
  if (const size_t slash = h.find('/'); slash != std::string::npos) h.resize(slash);
  return h;
}

std::vector<std::string> readConfiguredHostList(const nlohmann::json& cfg, const char* key) {
  std::vector<std::string> out;
  if (!cfg.is_object() || !cfg.contains(key) || !cfg[key].is_array()) return out;
  for (const auto& item : cfg[key]) {
    if (!item.is_string()) continue;
    if (std::string h = normalizeConfiguredHost(item.get<std::string>()); !h.empty()) out.push_back(std::move(h));
  }
  return out;
}

bool hostMatchesList(std::string_view host, const std::vector<std::string>& list) {
  auto base = [](std::string_view h) {
    const size_t cp = h.find(':');
    return (cp == std::string_view::npos) ? h : h.substr(0, cp);
  };
  const std::string_view target = base(host);
  return std::any_of(list.begin(), list.end(), [&](const std::string& item) { return base(item) == target; });
}

std::string stripAnsiCodes(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (size_t i = 0; i < sv.size(); ++i) {
    if (sv[i] == '\x1b' && i + 1 < sv.size() && sv[i + 1] == '[') {
      i += 2;
      while (i < sv.size() && !(sv[i] >= '@' && sv[i] <= '~')) ++i;
      continue;
    }
    out.push_back(sv[i]);
  }
  return out;
}

std::string firstNonEmptyLine(std::string_view sv) {
  for (size_t pos = 0; pos < sv.size();) {
    const size_t nl = sv.find('\n', pos);
    const std::string t = forgeTrimAscii(nl == std::string_view::npos ? sv.substr(pos) : sv.substr(pos, nl - pos));
    if (!t.empty()) return t;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return {};
}

std::string parseCliAuthAccount(std::string_view output) {
  const std::string clean = stripAnsiCodes(output);
  const std::string low = forgeLowerAscii(clean);
  auto readTokenAt = [&](std::string_view src, size_t start) -> std::string {
    while (start < src.size() && std::isspace(static_cast<unsigned char>(src[start]))) ++start;
    size_t end = start;
    while (end < src.size() && !std::isspace(static_cast<unsigned char>(src[end])) &&
           src[end] != '(' && src[end] != ')' && src[end] != ',' && src[end] != ';') {
      ++end;
    }
    return forgeTrimAscii(src.substr(start, end - start));
  };
  const size_t base = low.find("logged in to ");
  const std::string_view sub_low = (base == std::string::npos) ? std::string_view(low) : std::string_view(low).substr(base);
  const std::string_view sub_raw = (base == std::string::npos) ? std::string_view(clean) : std::string_view(clean).substr(base);
  for (std::string_view kw : {" account ", " as "}) {
    if (const size_t kp = sub_low.find(kw); kp != std::string_view::npos) {
      if (auto tok = readTokenAt(sub_raw, kp + kw.size()); !tok.empty()) return tok;
    }
  }
  return {};
}

std::string urlEncodeProjectSlug(std::string_view slug) {
  std::string out;
  out.reserve(slug.size() + 8);
  for (unsigned char c : slug) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') out.push_back(static_cast<char>(c));
    else if (c == '/') out += "%2F";
  }
  return out;
}

// 统计单个 unified diff 片段的新增/删除行数（排除 +++ / --- 文件头）
void countUnifiedDiffLines(std::string_view diff_text, int& additions, int& deletions) {
  for (size_t pos = 0; pos < diff_text.size();) {
    const size_t nl = diff_text.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos ? diff_text.substr(pos) : diff_text.substr(pos, nl - pos);
    if (!line.empty()) {
      if (line[0] == '+' && !line.starts_with("+++")) ++additions;
      else if (line[0] == '-' && !line.starts_with("---")) ++deletions;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
}

void parseGitLabNotesArray(const nlohmann::json& arr,
                           std::vector<ForgeReviewCommentItem>& out,
                           std::string_view discussion_id = {}) {
  if (!arr.is_array()) return;
  bool first_note = true;
  for (const auto& note : arr) {
    if (!note.is_object() || llm::jsonBoolOr(note, "system", false)) continue;
    const std::string body = forgeTrimAscii(llm::jsonStrOr(note, "body"));
    if (body.empty()) continue;
    ForgeReviewCommentItem cm;
    if (note.contains("id")) {
      cm.id = note["id"].is_number_integer() ? std::to_string(note["id"].get<int64_t>())
                                             : (note["id"].is_string() ? note["id"].get<std::string>() : std::string{});
    }
    if (!discussion_id.empty()) {
      cm.reply_to_id.assign(discussion_id);
      if (first_note && llm::jsonBoolOr(note, "resolvable", true)) cm.thread_id.assign(discussion_id);
    }
    first_note = false;
    if (note.contains("author") && note["author"].is_object()) {
      cm.author = llm::jsonStrOr(note["author"], "username", llm::jsonStrOr(note["author"], "name", "reviewer"));
    }
    if (note.contains("position") && note["position"].is_object()) {
      cm.path = llm::jsonStrOr(note["position"], "new_path", llm::jsonStrOr(note["position"], "old_path"));
      cm.line = llm::jsonIntOr(note["position"], "new_line", llm::jsonIntOr(note["position"], "old_line", 0));
    }
    cm.body = body;
    cm.created_at = llm::jsonStrOr(note, "created_at");
    cm.resolved = llm::jsonBoolOr(note, "resolved", false);
    out.push_back(std::move(cm));
  }
}

void parseGitLabDiscussionsArray(const nlohmann::json& arr, std::vector<ForgeReviewCommentItem>& out) {
  if (!arr.is_array()) return;
  for (const auto& disc : arr) {
    if (!disc.is_object() || !disc.contains("notes") || !disc["notes"].is_array()) continue;
    const std::string did = llm::jsonStrOr(disc, "id");
    parseGitLabNotesArray(disc["notes"], out, did);
  }
}

void parseGitLabMrSummaryArray(const nlohmann::json& arr,
                               const ParsedRemoteRepo& repo,
                               std::vector<ForgePrSummaryItem>& out) {
  if (!arr.is_array()) return;
  for (const auto& p : arr) {
    if (!p.is_object()) continue;
    ForgePrSummaryItem sm;
    sm.number = llm::jsonIntOr(p, "iid", 0);
    sm.host = repo.host;
    sm.repo_slug = repo.slug;
    sm.title = llm::jsonStrOr(p, "title");
    sm.head_branch = llm::jsonStrOr(p, "source_branch");
    const std::string raw_st = forgeLowerAscii(llm::jsonStrOr(p, "state", "opened"));
    sm.state = (raw_st == "merged") ? "MERGED" : (raw_st == "closed" ? "CLOSED" : "OPEN");
    if (p.contains("author") && p["author"].is_object()) {
      sm.author = llm::jsonStrOr(p["author"], "username", llm::jsonStrOr(p["author"], "name"));
    }
    sm.url = llm::jsonStrOr(p, "web_url");
    sm.updated_at = llm::jsonStrOr(p, "updated_at");
    sm.draft = llm::jsonBoolOr(p, "draft", llm::jsonBoolOr(p, "work_in_progress", false));
    if (sm.number > 0) out.push_back(std::move(sm));
  }
}

Result<agent::ProcessResult> runGlabApi(agent::IExecutionWorld& world,
                                        std::string_view method,
                                        std::string_view host,
                                        std::string_view slug,
                                        std::string_view suffix,
                                        bool prefer_placeholder,
                                        std::stop_token stop,
                                        size_t max_bytes = 512u * 1024u,
                                        std::string_view extra_args = {}) {
  const bool remote = world.isRemote();
  const std::string mflag = method.empty() ? std::string{} : (" -X " + std::string(method));
  const std::string hflag = host.empty() ? std::string{} : (" --hostname " + forgeShellSingleQuote(host, remote));
  const std::string eflag = extra_args.empty() ? std::string{} : (" " + std::string(extra_args));
  auto call = [&](std::string_view endpoint) {
    return forgeRunCli(world, "glab api" + mflag + hflag + " " + forgeShellSingleQuote(endpoint, remote) + eflag,
                       15'000, true, stop, max_bytes);
  };
  if (prefer_placeholder) {
    if (auto res = call("projects/:id/" + std::string(suffix)); res && res->exit_code == 0) return res;
  }
  const std::string proj = slug.empty() ? ":id" : urlEncodeProjectSlug(slug);
  return call("projects/" + proj + "/" + std::string(suffix));
}

const nlohmann::json* resolveGitLabDiffArray(const nlohmann::json& parsed) {
  if (parsed.is_array()) return &parsed;
  if (parsed.is_object() && parsed.contains("changes") && parsed["changes"].is_array()) return &parsed["changes"];
  return nullptr;
}

}  // namespace

std::string forgeTrimAscii(std::string_view sv) {
  size_t b = 0;
  size_t e = sv.size();
  while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

std::string forgeLowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string forgeUpperAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

std::string forgeShellSingleQuote(std::string_view s, bool is_remote) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') {
#if defined(_WIN32)
      out += is_remote ? "'\\''" : "''";
#else
      (void)is_remote;
      out += "'\\''";
#endif
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

std::string forgeNormalizeCheckState(std::string_view raw) {
  const std::string s = forgeLowerAscii(raw);
  if (s == "success" || s == "passed" || s == "completed_success") return "success";
  if (s == "failure" || s == "failed" || s == "error" || s == "timed_out" ||
      s == "action_required" || s == "startup_failure" || s == "canceled" || s == "cancelled") {
    return "failure";
  }
  if (s == "pending" || s == "in_progress" || s == "queued" || s == "running" ||
      s == "waiting" || s == "created" || s == "preparing") {
    return "pending";
  }
  return "neutral";
}

bool forgeIsHexCommitSha(std::string_view s) noexcept {
  if (s.size() != 40 && s.size() != 64) return false;
  for (unsigned char c : s) {
    if (!std::isxdigit(c)) return false;
  }
  return true;
}

bool forgeParseStrictPositiveInt(std::string_view raw, std::string& out_digits) {
  const std::string s = forgeTrimAscii(raw);
  if (s.empty() || !std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
    return false;
  }
  int val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  if (ec != std::errc{} || ptr != s.data() + s.size() || val <= 0) return false;
  out_digits = std::to_string(val);
  return true;
}

std::string forgeGitSafePrefix(bool is_remote) {
#if defined(_WIN32)
  if (!is_remote) return "git -c core.hooksPath=NUL -c core.fsmonitor=false ";
#else
  (void)is_remote;
#endif
  return "git -c core.hooksPath=/dev/null -c core.fsmonitor=false ";
}

ForgeHostRoutingConfig forgeReadHostRoutingConfig(const nlohmann::json& cfg) {
  return {readConfiguredHostList(cfg, "github_hosts"), readConfiguredHostList(cfg, "gitlab_hosts")};
}

// 平台判定优先级：用户配置 gitlab_hosts > 用户配置 github_hosts > 自动判定与 glab 已接纳主机
std::optional<ParsedRemoteRepo> forgeResolveRemoteRepo(std::string_view raw_url,
                                                       const std::vector<std::string>& admitted_glab_hosts,
                                                       const ForgeHostRoutingConfig& routing) {
  auto parsed = parseGitRemoteOrigin(raw_url, admitted_glab_hosts);
  if (!parsed) return std::nullopt;
  if (hostMatchesList(parsed->host, routing.gitlab_hosts)) parsed->forge_kind = "gitlab";
  else if (hostMatchesList(parsed->host, routing.github_hosts)) parsed->forge_kind = "github";
  return parsed;
}

std::optional<ParsedRemoteRepo> forgeDetectWorkspaceRemote(agent::IExecutionWorld& world,
                                                           const std::vector<std::string>& admitted_glab_hosts,
                                                           const ForgeHostRoutingConfig& routing,
                                                           std::stop_token stop,
                                                           std::string* err_out) {
  auto rem = forgeRunCli(world, forgeGitSafePrefix(world.isRemote()) + "remote get-url origin", 8'000, false, stop);
  if (!rem || rem->exit_code != 0) {
    if (err_out) *err_out = "Current workspace has no Git 'origin' remote.";
    return std::nullopt;
  }
  auto parsed = forgeResolveRemoteRepo(rem->stdout_text, admitted_glab_hosts, routing);
  if (!parsed && err_out) *err_out = "Unable to parse Git remote URL: " + forgeTrimAscii(rem->stdout_text);
  return parsed;
}

std::vector<GlabCliHostEntry> parseGlabAuthStatusJson(std::string_view stdout_json) {
  std::vector<GlabCliHostEntry> out;
  if (stdout_json.empty()) return out;
  auto body = nlohmann::json::parse(stdout_json, nullptr, false);
  if (!body.is_object() || !body.contains("hosts") || !body["hosts"].is_array()) return out;
  for (const auto& entry : body["hosts"]) {
    if (!entry.is_object() || !entry.contains("host") || !entry["host"].is_string()) continue;
    const std::string host = entry["host"].get<std::string>();
    const std::string subfolder = entry.value("subfolder", std::string{});
    if (!subfolder.empty() || !isValidForgeHost(host)) continue;

    const std::string state = entry.value("state", std::string{});
    const std::string tok_src = entry.value("token_source", std::string{});
    GlabHostSignIn sign_in = GlabHostSignIn::Unverified;
    if (state == "success") sign_in = GlabHostSignIn::Verified;
    else if (tok_src == "none") sign_in = GlabHostSignIn::None;
    out.push_back({forgeLowerAscii(host), sign_in});
  }
  return out;
}

std::vector<GlabCliHostEntry> probeGlabSignedInHosts(std::stop_token stop) {
  std::error_code ec;
  const auto cwd = std::filesystem::current_path(ec);
  exec::LocalWorld world(ec ? std::filesystem::path{} : cwd, agent::SandboxMode::DangerFullAccess);
  auto res = forgeRunCli(world, "glab auth status --all --output json", 6'000, true, stop);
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
  std::string url = forgeTrimAscii(raw_url);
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
    host = forgeLowerAscii(authority);
    path = std::string(after.substr(slash + 1));
  } else if (const size_t colon = url.find(':'); colon != std::string::npos) {
    std::string_view left = std::string_view(url).substr(0, colon);
    if (const size_t at = left.rfind('@'); at != std::string_view::npos) left = left.substr(at + 1);
    host = forgeLowerAscii(left);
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
  const bool known_glab = hostMatchesList(out.host, admitted_glab_hosts);
  out.forge_kind = (known_glab || out.host.find("gitlab") != std::string::npos) ? "gitlab" : "github";
  return out;
}

std::optional<ParsedChangeRequestUrl> parseChangeRequestUrl(std::string_view raw_url) {
  std::string u = forgeTrimAscii(raw_url);
  if (!(u.starts_with("https://") || u.starts_with("http://"))) return std::nullopt;
  if (const size_t q = u.find_first_of("?#"); q != std::string::npos) u.resize(q);
  while (!u.empty() && u.back() == '/') u.pop_back();
  const size_t scheme_end = u.find("://");
  const std::string_view after = std::string_view(u).substr(scheme_end + 3);
  const size_t slash = after.find('/');
  if (slash == std::string_view::npos) return std::nullopt;
  const std::string host = forgeLowerAscii(after.substr(0, slash));
  const std::string_view rest = after.substr(slash + 1);

  auto matchMarker = [&](std::string_view marker, const char* kind) -> std::optional<ParsedChangeRequestUrl> {
    const size_t pos = rest.find(marker);
    if (pos == std::string_view::npos) return std::nullopt;
    const std::string_view slug = rest.substr(0, pos);
    std::string_view num_sv = rest.substr(pos + marker.size());
    if (const size_t ns = num_sv.find('/'); ns != std::string_view::npos) num_sv = num_sv.substr(0, ns);
    std::string digits;
    if (!slug.empty() && forgeParseStrictPositiveInt(num_sv, digits)) {
      return ParsedChangeRequestUrl{kind, host, std::string(slug), std::atoi(digits.c_str()), u};
    }
    return std::nullopt;
  };
  if (auto mr = matchMarker("/-/merge_requests/", "gitlab")) return mr;
  return matchMarker("/pull/", "github");
}

std::string forgeCliErrText(const Result<agent::ProcessResult>& r) {
  if (!r) return r.error().message;
  const std::string msg = forgeTrimAscii(r->stderr_text.empty() ? r->stdout_text : r->stderr_text);
  return msg.empty() ? ("CLI exited with code " + std::to_string(r->exit_code)) : msg;
}

Result<agent::ProcessResult> forgeRunCli(agent::IExecutionWorld& world,
                                         std::string cmd,
                                         int timeout_ms,
                                         bool allow_network,
                                         std::stop_token stop,
                                         size_t max_output_bytes) {
  agent::ProcessRequest req;
  req.command = std::move(cmd);
  req.timeout_ms = timeout_ms;
  req.allow_network = allow_network;
  req.max_output_bytes = max_output_bytes;
  return world.runCommand(req, stop);
}

ForgeHostProbeResult probeForgeHostAuthSync(std::string_view platform, std::string_view host, std::stop_token stop) {
  const bool is_gitlab = (forgeLowerAscii(forgeTrimAscii(platform)) == "gitlab");
  const std::string default_host = is_gitlab ? "gitlab.com" : "github.com";
  const std::string cli = is_gitlab ? "glab" : "gh";
  const std::string norm_host = host.empty() ? default_host : forgeLowerAscii(forgeTrimAscii(host));

  ForgeHostProbeResult res;
  res.platform = is_gitlab ? "gitlab" : "github";
  res.host = norm_host;
  res.login_command = (norm_host == default_host) ? (cli + " auth login") : (cli + " auth login --hostname " + norm_host);

  std::error_code ec;
  const auto cwd = std::filesystem::current_path(ec);
  exec::LocalWorld world(ec ? std::filesystem::path{} : cwd, agent::SandboxMode::DangerFullAccess);
  auto r = forgeRunCli(world, cli + " auth status --hostname " + forgeShellSingleQuote(norm_host, false),
                       8'000, true, stop, 128u * 1024u);
  if (!r) {
    res.message = r.error().message;
    return res;
  }

  const std::string combined = stripAnsiCodes(r->stdout_text + "\n" + r->stderr_text);
  const std::string low = forgeLowerAscii(combined);
  if (low.find("not recognized") != std::string::npos ||
      low.find("command not found") != std::string::npos ||
      low.find("executable file not found") != std::string::npos) {
    res.cli_installed = false;
    res.authenticated = false;
    res.message = is_gitlab ? "GitLab CLI ('glab') is not installed." : "GitHub CLI ('gh') is not installed.";
    return res;
  }

  res.cli_installed = true;
  if (r->exit_code == 0) {
    res.authenticated = true;
    res.account = parseCliAuthAccount(combined);
    res.message = res.account.empty() ? ("Signed in to " + norm_host)
                                      : ("Signed in to " + norm_host + " as " + res.account);
  } else {
    res.authenticated = false;
    res.message = firstNonEmptyLine(r->stderr_text.empty() ? r->stdout_text : r->stderr_text);
    if (res.message.empty()) res.message = "Not signed in to " + norm_host;
  }
  return res;
}

ForgePrView fetchGitLabSnapshotSync(agent::IExecutionWorld& world,
                                    const ParsedRemoteRepo& repo,
                                    std::string_view current_head,
                                    std::optional<int> explicit_mr_iid,
                                    std::stop_token stop) {
  ForgePrView out;
  out.fetched_at_ms = nowEpochMs();
  out.forge_kind = "gitlab";
  out.host = repo.host;
  out.repo_slug = repo.slug;
  if (!current_head.empty()) out.head_branch = std::string(current_head);

  const bool remote_world = world.isRemote();
  const std::string gl_repo = repo.host + "/" + repo.slug;
  const std::string glab_signin =
      (repo.host != "gitlab.com") ? ("glab auth login --hostname " + repo.host) : std::string{"glab auth login"};

  std::string cmd = "glab mr view ";
  if (explicit_mr_iid.has_value()) {
    cmd += std::to_string(*explicit_mr_iid) + " -R " + forgeShellSingleQuote(gl_repo, remote_world) + " ";
  } else if (!current_head.empty()) {
    cmd += forgeShellSingleQuote(current_head, remote_world) + " ";
  }
  cmd += "-F json";

  auto fetchOpenMrs = [&]() {
    if (stop.stop_requested()) return;
    auto lr = forgeRunCli(world, "glab mr list -R " + forgeShellSingleQuote(gl_repo, remote_world) +
                                     " --per-page 25 -F json",
                          10'000, true, stop);
    if (lr && lr->exit_code == 0) {
      if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
        parseGitLabMrSummaryArray(arr, repo, out.open_prs);
      }
    }
  };

  auto mr_res = forgeRunCli(world, std::move(cmd), 20'000, true, stop);
  if (!mr_res || mr_res->exit_code != 0) {
    const std::string err_l = mr_res ? forgeLowerAscii(mr_res->stderr_text + " " + mr_res->stdout_text) : std::string{};
    if (err_l.find("command not found") != std::string::npos || err_l.find("not recognized") != std::string::npos) {
      out.readiness = ForgePrView::Readiness::CliUnavailable;
      out.sign_in_command = "winget install GLab.GLab";
      out.status_message = "GitLab CLI ('glab') is not installed. Install it and run '" + glab_signin + "'.";
    } else if (err_l.find("auth login") != std::string::npos || err_l.find("401") != std::string::npos ||
               err_l.find("unauthorized") != std::string::npos) {
      out.readiness = ForgePrView::Readiness::Unauthenticated;
      out.sign_in_command = glab_signin;
      out.status_message = "Run '" + glab_signin + "' to view Merge Request status.";
    } else {
      out.readiness = ForgePrView::Readiness::NoChangeRequest;
      out.status_message = "No open Merge Request found for the current branch.";
      fetchOpenMrs();
    }
    return out;
  }

  try {
    auto j = nlohmann::json::parse(mr_res->stdout_text);
    out.readiness = ForgePrView::Readiness::Ready;
    out.number = llm::jsonIntOr(j, "iid", 0);
    out.title = llm::jsonStrOr(j, "title");
    out.url = llm::jsonStrOr(j, "web_url");
    const std::string mr_st = forgeLowerAscii(llm::jsonStrOr(j, "state", "opened"));
    out.state = (mr_st == "merged") ? "MERGED" : (mr_st == "closed" ? "CLOSED" : "OPEN");
    out.draft = llm::jsonBoolOr(j, "draft", llm::jsonBoolOr(j, "work_in_progress", false));
    out.head_branch = llm::jsonStrOr(j, "source_branch");
    out.base_branch = llm::jsonStrOr(j, "target_branch");
    out.head_sha = llm::jsonStrOr(j, "sha");
    if (j.contains("diff_refs") && j["diff_refs"].is_object()) {
      const auto& dr = j["diff_refs"];
      out.base_sha = llm::jsonStrOr(dr, "base_sha");
      out.start_sha = llm::jsonStrOr(dr, "start_sha");
      if (const std::string hs = llm::jsonStrOr(dr, "head_sha"); !hs.empty()) out.head_sha = hs;
    }
    out.auto_merge_enabled =
        llm::jsonBoolOr(j, "merge_when_pipeline_succeeds", llm::jsonBoolOr(j, "auto_merge_enabled", false));

    const std::string dms = forgeUpperAscii(llm::jsonStrOr(j, "detailed_merge_status", llm::jsonStrOr(j, "merge_status")));
    if (dms == "MERGEABLE" || dms == "CAN_BE_MERGED") out.merge_state = "CLEAN";
    else if (dms == "CONFLICT" || dms == "CANNOT_BE_MERGED") out.merge_state = "CONFLICTING";
    else if (!dms.empty()) out.merge_state = dms;
    if (llm::jsonBoolOr(j, "approved", false)) out.review_decision = "APPROVED";

    if (j.contains("head_pipeline") && j["head_pipeline"].is_object()) {
      const auto& hp = j["head_pipeline"];
      ForgeCheckItem ci;
      ci.name = "GitLab Pipeline #" + std::to_string(llm::jsonIntOr(hp, "id", 0));
      ci.state = forgeNormalizeCheckState(llm::jsonStrOr(hp, "status"));
      ci.url = llm::jsonStrOr(hp, "web_url");
      out.checks_rollup = ci.state;
      out.checks.push_back(std::move(ci));
    } else {
      out.checks_rollup = "none";
    }

    const bool prefer_placeholder = !explicit_mr_iid.has_value();
    // 1) 拉取 MR 讨论串（携带 discussion_id 供线程回复与行级定位）
    if (out.number > 0 && !stop.stop_requested()) {
      auto disc_res = runGlabApi(world, {}, repo.host, repo.slug,
                                 "merge_requests/" + std::to_string(out.number) + "/discussions?per_page=100",
                                 prefer_placeholder, stop);
      if (disc_res && disc_res->exit_code == 0) {
        if (auto arr = nlohmann::json::parse(disc_res->stdout_text, nullptr, false); arr.is_array()) {
          parseGitLabDiscussionsArray(arr, out.comments);
        }
      }
    }
    // 2) 拉取 MR 变更文件列表并从 diff 统计 +/- 行数（4 MiB 上限防止 JSON 截断）
    if (out.number > 0 && !stop.stop_requested()) {
      auto diffs_res = runGlabApi(world, {}, repo.host, repo.slug,
                                  "merge_requests/" + std::to_string(out.number) + "/diffs?per_page=100",
                                  prefer_placeholder, stop, kGitLabDiffsApiMaxBytes);
      if (diffs_res && diffs_res->exit_code == 0) {
        auto parsed = nlohmann::json::parse(diffs_res->stdout_text, nullptr, false);
        if (const auto* arr = resolveGitLabDiffArray(parsed)) {
          for (const auto& entry : *arr) {
            if (!entry.is_object()) continue;
            ForgeChangedFileItem fi;
            fi.path = llm::jsonStrOr(entry, "new_path", llm::jsonStrOr(entry, "old_path"));
            if (fi.path.empty()) continue;
            countUnifiedDiffLines(llm::jsonStrOr(entry, "diff"), fi.additions, fi.deletions);
            out.additions += fi.additions;
            out.deletions += fi.deletions;
            out.changed_files.push_back(std::move(fi));
          }
        }
      }
    }
    // 3) 拉取当前仓库最近 OPEN MR 列表填充 open_prs，确保右侧切换栏开箱可用
    fetchOpenMrs();
    return out;
  } catch (const std::exception& e) {
    out.readiness = ForgePrView::Readiness::Error;
    out.status_message = std::string("Failed parsing 'glab mr view' JSON: ") + e.what();
    return out;
  }
}

ForgePrListResult fetchGitLabMrListSync(agent::IExecutionWorld& world,
                                        const ParsedRemoteRepo& repo,
                                        const ForgePrListFilter& filter,
                                        std::stop_token stop) {
  ForgePrListResult out;
  out.fetched_at_ms = nowEpochMs();
  const bool remote_world = world.isRemote();
  const std::string st = forgeUpperAscii(forgeTrimAscii(filter.state));
  std::string author = forgeTrimAscii(filter.author);
  if (!author.empty() && author.front() == '@') author.erase(author.begin());

  std::string cmd =
      "glab mr list -R " + forgeShellSingleQuote(repo.host + "/" + repo.slug, remote_world) + " --per-page 30 -F json";
  if (st == "MERGED") cmd += " --merged";
  else if (st == "CLOSED") cmd += " --closed";
  else if (st == "ALL") cmd += " --all";
  if (!author.empty()) cmd += " --author " + forgeShellSingleQuote(author, remote_world);

  auto lr = forgeRunCli(world, std::move(cmd), 12'000, true, stop);
  if (!lr || lr->exit_code != 0) {
    out.error = forgeCliErrText(lr);
    return out;
  }
  if (auto arr = nlohmann::json::parse(lr->stdout_text, nullptr, false); arr.is_array()) {
    parseGitLabMrSummaryArray(arr, repo, out.items);
  }
  return out;
}

std::string fetchGitLabMrDiffSync(agent::IExecutionWorld& world,
                                  const ForgePrView& prior,
                                  std::stop_token stop,
                                  std::string* err_out) {
  if (prior.number <= 0) {
    if (err_out) *err_out = "Missing Merge Request IID.";
    return {};
  }
  auto res = runGlabApi(world, {}, prior.host, prior.repo_slug,
                        "merge_requests/" + std::to_string(prior.number) + "/diffs?per_page=100",
                        prior.repo_slug.empty(), stop, kGitLabDiffsApiMaxBytes);
  if (!res || res->exit_code != 0) {
    if (err_out) *err_out = forgeCliErrText(res);
    return {};
  }
  auto parsed = nlohmann::json::parse(res->stdout_text, nullptr, false);
  const auto* arr = resolveGitLabDiffArray(parsed);
  if (!arr) {
    if (err_out) *err_out = "Failed parsing GitLab MR diffs JSON.";
    return {};
  }

  std::string unified;
  unified.reserve(std::min<size_t>(res->stdout_text.size(), kForgeMaxDiffBytes));
  bool truncated = false;
  for (const auto& entry : *arr) {
    if (!entry.is_object()) continue;
    const std::string old_p = llm::jsonStrOr(entry, "old_path");
    const std::string new_p = llm::jsonStrOr(entry, "new_path", old_p);
    const std::string body = llm::jsonStrOr(entry, "diff");
    std::string block;
    if (!body.starts_with("diff --git ")) {
      const std::string& a_p = old_p.empty() ? new_p : old_p;
      block += "diff --git a/" + a_p + " b/" + new_p + "\n";
      block += llm::jsonBoolOr(entry, "new_file", false) ? "--- /dev/null\n" : ("--- a/" + a_p + "\n");
      block += llm::jsonBoolOr(entry, "deleted_file", false) ? "+++ /dev/null\n" : ("+++ b/" + new_p + "\n");
    }
    block += body;
    if (!block.empty() && block.back() != '\n') block.push_back('\n');
    if (unified.size() + block.size() > kForgeMaxDiffBytes) {
      if (kForgeMaxDiffBytes > unified.size()) {
        unified += utf::capUtf8Prefix(block, kForgeMaxDiffBytes - unified.size());
      }
      truncated = true;
      break;
    }
    unified += block;
  }
  if (truncated) {
    if (const size_t nl = unified.rfind('\n'); nl != std::string::npos && nl + 1 < unified.size()) {
      unified.resize(nl + 1);
    }
    unified += "\n... [diff truncated at 512 KiB]\n";
  }
  return unified;
}

std::string runGitLabWriteActionSync(agent::IExecutionWorld& world,
                                     const ForgePrView& prior,
                                     std::string_view action,
                                     std::string_view param,
                                     std::stop_token stop) {
  const bool remote_world = world.isRemote();
  const std::string num_arg = prior.number > 0 ? (" " + std::to_string(prior.number)) : std::string{};
  std::string repo_flag;
  if (!prior.repo_slug.empty()) {
    const std::string gl_repo = !prior.host.empty() ? (prior.host + "/" + prior.repo_slug) : prior.repo_slug;
    repo_flag = " -R " + forgeShellSingleQuote(gl_repo, remote_world);
  }
  auto run = [&](std::string cmd) -> std::string {
    auto r = forgeRunCli(world, std::move(cmd), 30'000, true, stop);
    return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
  };

  if (action == "merge") {
    const std::string m = param.empty() ? "merge" : forgeLowerAscii(param);
    std::string cmd = "glab mr merge" + num_arg + repo_flag + " -y";
    if (m == "squash") cmd += " --squash";
    else if (m == "rebase") cmd += " --rebase";
    if (forgeIsHexCommitSha(prior.head_sha)) cmd += " --sha " + prior.head_sha;
    return run(std::move(cmd));
  }
  if (action == "ready") return run("glab mr update" + num_arg + repo_flag + " --ready");
  if (action == "close") return run("glab mr close" + num_arg + repo_flag);
  if (action == "reopen") return run("glab mr reopen" + num_arg + repo_flag);
  if (action == "auto_merge") {
    const std::string p = forgeLowerAscii(param);
    if (p != "off") {
      std::string method = "merge";
      if (const size_t bar = p.find('|'); bar != std::string::npos) {
        const std::string m = p.substr(bar + 1);
        if (m == "squash" || m == "rebase") method = m;
      }
      std::string cmd = "glab mr merge" + num_arg + repo_flag + " -y --auto-merge";
      if (method == "squash") cmd += " --squash";
      else if (method == "rebase") cmd += " --rebase";
      if (forgeIsHexCommitSha(prior.head_sha)) cmd += " --sha " + prior.head_sha;
      return run(std::move(cmd));
    }
    if (prior.number <= 0) return "Missing Merge Request IID.";
    auto r = runGlabApi(world, "POST", prior.host, prior.repo_slug,
                        "merge_requests/" + std::to_string(prior.number) + "/cancel_merge_when_pipeline_succeeds",
                        prior.repo_slug.empty(), stop);
    return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
  }
  if (action == "rerun") {
    for (const auto& ck : prior.checks) {
      if (const size_t hp = ck.name.find('#'); hp != std::string::npos) {
        const std::string pid = forgeTrimAscii(std::string_view(ck.name).substr(hp + 1));
        if (!pid.empty() && std::all_of(pid.begin(), pid.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
          auto r = runGlabApi(world, "POST", prior.host, prior.repo_slug, "pipelines/" + pid + "/retry",
                              prior.repo_slug.empty(), stop);
          if (r && r->exit_code == 0) return {};
          break;
        }
      }
    }
    return run("glab ci retry");
  }
  if (action == "review") {
    const size_t bar = param.find('|');
    const std::string kind = (bar == std::string_view::npos) ? std::string(param) : std::string(param.substr(0, bar));
    const std::string body =
        forgeTrimAscii((bar == std::string_view::npos) ? std::string_view{} : param.substr(bar + 1));
    if (kind == "approve") {
      std::string err = run("glab mr approve" + num_arg + repo_flag);
      if (!err.empty()) return err;
      if (!body.empty()) {
        return run("glab mr note" + num_arg + repo_flag + " -m " + forgeShellSingleQuote(body, remote_world));
      }
      return {};
    }
    if (!body.empty()) return run("glab mr note" + num_arg + repo_flag + " -m " + forgeShellSingleQuote(body, remote_world));
    return "Review comment body is required.";
  }
  // 创建 GitLab MR 行级讨论（基于 diff_refs 定位目标文件新行号）
  if (action == "line_comment") {
    if (prior.number <= 0) return "Missing Merge Request IID.";
    auto j = nlohmann::json::parse(param, nullptr, false);
    const std::string path = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "path")) : std::string{};
    const int line = j.is_object() ? llm::jsonIntOr(j, "line", 0) : 0;
    const std::string body = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "body")) : std::string{};
    if (path.empty() || line <= 0 || body.empty()) return "Invalid line comment parameters.";

    std::string base_sha = prior.base_sha;
    std::string start_sha = prior.start_sha;
    std::string head_sha = prior.head_sha;
    if (base_sha.empty() || start_sha.empty() || head_sha.empty()) {
      auto mr = runGlabApi(world, {}, prior.host, prior.repo_slug,
                           "merge_requests/" + std::to_string(prior.number), prior.repo_slug.empty(), stop);
      if (mr && mr->exit_code == 0) {
        if (auto mj = nlohmann::json::parse(mr->stdout_text, nullptr, false);
            mj.is_object() && mj.contains("diff_refs") && mj["diff_refs"].is_object()) {
          const auto& dr = mj["diff_refs"];
          if (base_sha.empty()) base_sha = llm::jsonStrOr(dr, "base_sha");
          if (start_sha.empty()) start_sha = llm::jsonStrOr(dr, "start_sha");
          if (head_sha.empty()) head_sha = llm::jsonStrOr(dr, "head_sha");
        }
      }
    }
    if (base_sha.empty() || start_sha.empty() || head_sha.empty()) {
      return "Unable to resolve GitLab MR diff_refs (base_sha/start_sha/head_sha).";
    }
    const std::string fields =
        "-f " + forgeShellSingleQuote("body=" + body, remote_world) +
        " -f " + forgeShellSingleQuote("position[position_type]=text", remote_world) +
        " -f " + forgeShellSingleQuote("position[base_sha]=" + base_sha, remote_world) +
        " -f " + forgeShellSingleQuote("position[start_sha]=" + start_sha, remote_world) +
        " -f " + forgeShellSingleQuote("position[head_sha]=" + head_sha, remote_world) +
        " -f " + forgeShellSingleQuote("position[new_path]=" + path, remote_world) +
        " -f " + forgeShellSingleQuote("position[old_path]=" + path, remote_world) +
        " -F " + forgeShellSingleQuote("position[new_line]=" + std::to_string(line), remote_world);
    auto r = runGlabApi(world, "POST", prior.host, prior.repo_slug,
                        "merge_requests/" + std::to_string(prior.number) + "/discussions",
                        prior.repo_slug.empty(), stop, 128u * 1024u, fields);
    return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
  }
  // 回复 GitLab MR 已有讨论线程
  if (action == "reply_comment") {
    if (prior.number <= 0) return "Missing Merge Request IID.";
    auto j = nlohmann::json::parse(param, nullptr, false);
    const std::string cid = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "comment_id")) : std::string{};
    const std::string body = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "body")) : std::string{};
    if (!isValidGitLabDiscussionId(cid) || body.empty()) {
      return "Invalid discussion reply parameters.";
    }
    const std::string fields = "-f " + forgeShellSingleQuote("body=" + body, remote_world);
    auto r = runGlabApi(world, "POST", prior.host, prior.repo_slug,
                        "merge_requests/" + std::to_string(prior.number) + "/discussions/" + cid + "/notes",
                        prior.repo_slug.empty(), stop, 128u * 1024u, fields);
    return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
  }
  // 切换 GitLab MR 讨论线程已解决状态
  if (action == "resolve_thread") {
    if (prior.number <= 0) return "Missing Merge Request IID.";
    auto j = nlohmann::json::parse(param, nullptr, false);
    const std::string did = j.is_object() ? forgeTrimAscii(llm::jsonStrOr(j, "thread_id")) : std::string{};
    const bool want_resolved = j.is_object() && llm::jsonBoolOr(j, "resolved", true);
    if (!isValidGitLabDiscussionId(did)) return "Invalid GitLab discussion ID.";
    const std::string fields = want_resolved ? "-f resolved=true" : "-f resolved=false";
    auto r = runGlabApi(world, "PUT", prior.host, prior.repo_slug,
                        "merge_requests/" + std::to_string(prior.number) + "/discussions/" + did,
                        prior.repo_slug.empty(), stop, 128u * 1024u, fields);
    return (!r || r->exit_code != 0) ? forgeCliErrText(r) : std::string{};
  }
  if (action == "checkout") {
    std::string num;
    if (!forgeParseStrictPositiveInt(param, num)) return "Invalid Merge Request IID for checkout.";
    return run("glab mr checkout " + num + repo_flag);
  }
  if (action == "set_viewed") return {};
  return "Unsupported GitLab forge action: " + std::string(action);
}

}  // namespace dsh::plugin
