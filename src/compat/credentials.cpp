#include "compat/credentials.h"

#include "base/utf.h"
#include "compat/credentials_document_internal.h"
#include "compat/credentials_yaml_internal.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <unordered_set>
#include <vector>

#if !defined(_WIN32)
#  include <sys/stat.h>
#endif

namespace dsh::compat {

namespace {

std::string getEnvValue(std::string_view key) {
  const std::string k(key);
#if defined(_WIN32)
  const std::wstring wk = utf::utf8ToWide(k);
  if (const wchar_t* v = _wgetenv(wk.c_str()); v && *v) {
    return utf::wideToUtf8(v);
  }
  return {};
#else
  if (const char* v = std::getenv(k.c_str()); v && *v) {
    return v;
  }
  return {};
#endif
}

std::optional<std::string> readTextFile(const std::filesystem::path& path) {
  std::ifstream in(toNativeLongPath(path), std::ios::binary);
  if (!in.is_open()) return std::nullopt;
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// 读凭据文件：不存在 → nullopt；其它打开/读取失败 → 错误（不能当成空文档而覆盖写）
Result<std::optional<std::string>> readTextFileChecked(const std::filesystem::path& path) {
  const auto native = toNativeLongPath(path);
  std::error_code ec;
  const bool exists = std::filesystem::exists(native, ec);
  if (ec) {
    return Error::make(ErrorDomain::Credential, "CREDENTIALS_READ_FAILED",
                       "Failed to inspect credentials file: " + ec.message());
  }
  if (!exists) return std::optional<std::string>{std::nullopt};
  std::ifstream in(native, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Credential, "CREDENTIALS_READ_FAILED",
                       "Failed to open credentials file");
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    return Error::make(ErrorDomain::Credential, "CREDENTIALS_READ_FAILED",
                       "Failed to read credentials file");
  }
  return std::optional<std::string>{ss.str()};
}

// 读取与分类统一出口：不存在返回空文本；内容被本版本拒绝时只携带分类原因，不携带文档原文。
struct CheckedCredentialsText {
  std::optional<std::string> text;
  std::optional<CredentialsDocumentIssue> issue;
};

Result<CheckedCredentialsText> readAndClassifyCredentialsFile(const std::filesystem::path& path) {
  auto text_res = readTextFileChecked(path);
  if (!text_res) return text_res.error();
  CheckedCredentialsText out;
  if (!text_res.value().has_value()) return out;
  std::string document = std::move(*text_res.value());
  utf::stripUtf8BomInPlace(document);
  out.issue = cred_doc::classifyDocument(document);
  if (!out.issue.has_value()) out.text = std::move(document);
  return out;
}

// 把顶层 flow 写法 `refs: {A: "1", B: "2"}` 展开成块写法，避免 setRef 再追加一个重复的顶层 refs 键
void expandFlowRefsSection(std::vector<std::string>& lines) {
  for (size_t i = 0; i < lines.size(); ++i) {
    if (!lines[i].starts_with("refs:")) continue;
    const std::string rest_owned = cred_yaml::trim(std::string_view(lines[i]).substr(5));
    const std::string_view rest = rest_owned;
    if (rest.empty() || rest.front() != '{') continue;
    // 找到与开头 { 匹配的右括号（引号感知），尾注释里出现 } 也不会误判
    size_t close = std::string_view::npos;
    int brace_depth = 0;
    bool in_dq = false, in_sq = false;
    for (size_t k = 0; k < rest.size(); ++k) {
      const char c = rest[k];
      if (in_dq) {
        if (c == '\\') ++k;
        else if (c == '"') in_dq = false;
        continue;
      }
      if (in_sq) {
        if (c == '\'') in_sq = false;
        continue;
      }
      if (c == '"') in_dq = true;
      else if (c == '\'') in_sq = true;
      else if (c == '{') ++brace_depth;
      else if (c == '}') {
        --brace_depth;
        if (brace_depth == 0) { close = k; break; }
      }
    }
    if (close == std::string_view::npos) continue;
    const std::string_view body = rest.substr(1, close - 1);

    std::vector<std::string> block;
    block.push_back("refs:");
    size_t pos = 0;
    while (pos < body.size()) {
      size_t end = body.size();
      int depth = 0;
      bool in_dq = false, in_sq = false;
      for (size_t k = pos; k < body.size(); ++k) {
        const char c = body[k];
        if (in_dq) {
          if (c == '\\') ++k;
          else if (c == '"') in_dq = false;
        } else if (in_sq) {
          if (c == '\'') in_sq = false;
        } else if (c == '"') {
          in_dq = true;
        } else if (c == '\'') {
          in_sq = true;
        } else if (c == '{' || c == '[') {
          ++depth;
        } else if (c == '}' || c == ']') {
          --depth;
        } else if (c == ',' && depth == 0) {
          end = k;
          break;
        }
      }
      const std::string item = cred_yaml::trim(body.substr(pos, end - pos));
      if (!item.empty()) block.push_back("  " + item);
      pos = end + 1;
    }
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(i), block.begin(), block.end());
    i += block.size();
  }
}

bool isUnsignedIntegerLiteral(std::string_view s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}


// ---- 文档校验与恢复（对应上游 credentials-local/document-recovery） ----

std::string pathTextForMessage(const std::filesystem::path& p) {
#if defined(_WIN32)
  return utf::wideToUtf8(p.wstring());
#else
  return p.string();
#endif
}

// 只由分类与通过语法的键名/行列号组成，绝不拼接文档原文。
std::string credentialsIssueDescription(const CredentialsDocumentIssue& issue) {
  if (issue.kind == CredentialsIssueKind::Syntax) {
    if (issue.line.has_value() && issue.column.has_value()) {
      return "syntax error near line " + std::to_string(*issue.line) + ", column " +
             std::to_string(*issue.column);
    }
    if (issue.line.has_value()) return "syntax error near line " + std::to_string(*issue.line);
    return "syntax error";
  }
  if (issue.kind == CredentialsIssueKind::Version) {
    return "the document declares a version this build does not read";
  }
  if (issue.kind == CredentialsIssueKind::Entry) {
    if (issue.section.has_value() && issue.key.has_value()) {
      return "the entry \"" + *issue.key + "\" under " + *issue.section + " is not valid";
    }
    if (issue.section.has_value() && issue.line.has_value()) {
      return "the entry at line " + std::to_string(*issue.line) + " under " + *issue.section +
             " is not valid";
    }
    return "an entry is not valid";
  }
  return "the content is not in the credentials file format";
}

}  // namespace

CredentialStore::CredentialStore(std::filesystem::path dsh_home,
                                 std::optional<std::filesystem::path> project_cwd)
    : dsh_home_(std::move(dsh_home)),
      file_path_(dsh_home_ / ".credentials.yaml"),
      project_cwd_(std::move(project_cwd)),
      managed_file_only_(false) {}

CredentialStore::CredentialStore(ManagedOnlyTag, std::filesystem::path file_path)
    : file_path_(std::move(file_path)),
      managed_file_only_(true) {}

CredentialStore CredentialStore::managedFileOnly(std::filesystem::path file_path) {
  return CredentialStore(ManagedOnlyTag{}, std::move(file_path));
}

std::string CredentialStore::describeDocumentFailure(const CredentialsDocumentFailure& failure) {
  return "credentials-local: invalid document at " + pathTextForMessage(failure.path) + ": " +
         credentialsIssueDescription(failure.issue);
}

Result<std::optional<CredentialsDocumentFailure>> CredentialStore::inspectDocument(
    const std::filesystem::path& file_path) {
  CredentialStore store = CredentialStore::managedFileOnly(file_path);
  auto perm = store.assertOwnerOnly();
  if (!perm) return perm.error();
  auto checked = readAndClassifyCredentialsFile(file_path);
  if (!checked) return checked.error();
  if (checked.value().issue.has_value()) {
    CredentialsDocumentFailure failure;
    failure.path = file_path;
    failure.issue = std::move(*checked.value().issue);
    return std::optional<CredentialsDocumentFailure>{std::move(failure)};
  }
  return std::optional<CredentialsDocumentFailure>{std::nullopt};
}

Result<std::optional<std::string>> CredentialStore::readValidatedDocument() const {
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();
  auto checked = readAndClassifyCredentialsFile(file_path_);
  if (!checked) return checked.error();
  if (checked.value().issue.has_value()) {
    CredentialsDocumentFailure failure{file_path_, *checked.value().issue};
    return Error::make(ErrorDomain::Credential, "CREDENTIALS_DOCUMENT_INVALID",
                       describeDocumentFailure(failure));
  }
  return checked.value().text;
}

Result<std::optional<std::filesystem::path>> CredentialStore::resetDocument(
    const std::filesystem::path& file_path) {
  auto fail = [&](const std::string& reason) {
    return Error::make(ErrorDomain::Credential, "CREDENTIALS_DOCUMENT_RESET_FAILED",
                       "credentials-local: could not move " + pathTextForMessage(file_path) +
                           " aside: " + reason);
  };
  auto lock = FileLock::acquire(file_path, 30'000);
  if (!lock) return fail(lock.error().message);
  std::error_code ec;
  const auto native = toNativeLongPath(file_path);
  const bool exists = std::filesystem::exists(native, ec);
  if (ec) return fail(ec.message());
  if (!exists) return std::optional<std::filesystem::path>{std::nullopt};
  const int64_t stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  const std::string base_suffix = ".bak-" + std::to_string(stamp);
  auto backupFor = [&](const std::string& suffix) {
#if defined(_WIN32)
    return std::filesystem::path(file_path.native() + utf::utf8ToWide(suffix));
#else
    return std::filesystem::path(file_path.native() + suffix);
#endif
  };
  // 锁内找出未被占用的备份名，避免覆盖已有备份；任何改名失败都保留原文件。
  std::filesystem::path backup = backupFor(base_suffix);
  for (int ordinal = 1;; ++ordinal) {
    std::error_code exists_ec;
    const bool taken = std::filesystem::exists(toNativeLongPath(backup), exists_ec);
    if (exists_ec) return fail(exists_ec.message());
    if (!taken) break;
    backup = backupFor(base_suffix + "-" + std::to_string(ordinal));
  }
  std::error_code rename_ec;
  std::filesystem::rename(native, toNativeLongPath(backup), rename_ec);
  if (rename_ec) return fail(rename_ec.message());
  return std::optional<std::filesystem::path>{backup};
}

std::wstring CredentialStore::relaunchCommandLine(std::wstring_view command_line,
                                                 bool credentials_reset_notice) {
  const std::vector<std::wstring> tokens = cred_doc::splitCommandLine(command_line);
  std::wstring out;
  for (const auto& token : tokens) {
    // 重启默认丢掉旧提示参数；只有紧随凭据重置的那次重启才追加。
    if (token == L"--credentials-reset") continue;
    if (!out.empty()) out.push_back(L' ');
    out += token;
  }
  if (credentials_reset_notice) {
    if (!out.empty()) out.push_back(L' ');
    out += L"--credentials-reset";
  }
  return out;
}

Result<void> CredentialStore::assertOwnerOnly() const {
#if defined(_WIN32)
  return Result<void>::success();
#else
  struct stat st{};
  if (::stat(file_path_.c_str(), &st) != 0) {
    return Result<void>::success();
  }
  if ((st.st_mode & 0077) != 0) {
    return Error::make(ErrorDomain::Credential, "INSECURE_CREDENTIALS_PERMISSIONS",
                       "Credentials file is readable beyond its owner; run 'chmod 600' on " +
                           file_path_.string());
  }
  return Result<void>::success();
#endif
}

std::unordered_map<std::string, std::string> CredentialStore::parseDotEnv(std::string_view text) {
  std::unordered_map<std::string, std::string> out;
  text = utf::stripUtf8Bom(text);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) end = text.size();
    std::string line = cred_yaml::trim(text.substr(pos, end - pos));
    pos = end + 1;
    if (line.empty() || line.front() == '#') continue;
    if (line.starts_with("export ")) {
      line = cred_yaml::trim(std::string_view(line).substr(7));
    }
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = cred_yaml::trim(std::string_view(line).substr(0, eq));
    std::string val = cred_yaml::unquoteYamlScalar(std::string_view(line).substr(eq + 1));
    if (!key.empty()) {
      out[std::move(key)] = std::move(val);
    }
  }
  return out;
}

Result<std::unordered_map<std::string, std::string>> CredentialStore::readManagedRefs() const {
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  std::unordered_map<std::string, std::string> refs;
  auto text_res = readValidatedDocument();
  if (!text_res) return text_res.error();
  if (!text_res.value().has_value()) return refs;
  const std::string& text = *text_res.value();

  auto lines = cred_yaml::splitDocumentLines(text);
  expandFlowRefsSection(lines);

  // refs 与 records 严格隔离，仅读取顶层 refs: 节
  bool in_refs = false;
  size_t refs_indent = 0;
  size_t idx = 0;
  while (idx < lines.size()) {
    const std::string& raw_line = lines[idx];
    size_t indent = 0;
    while (indent < raw_line.size() && raw_line[indent] == ' ') ++indent;
    std::string_view trimmed = std::string_view(raw_line).substr(indent);
    ++idx;
    if (trimmed.empty() || trimmed.front() == '#') continue;

    if (indent == 0) {
      in_refs = cred_yaml::isTopLevelSectionHeader(trimmed, "refs");
      refs_indent = 0;
      continue;
    }

    if (in_refs) {
      if (refs_indent == 0) refs_indent = indent;
      if (indent != refs_indent) continue;
      const size_t colon = cred_yaml::findYamlKeyColon(trimmed);
      if (colon == std::string_view::npos) continue;
      std::string key = cred_yaml::unquoteYamlScalar(trimmed.substr(0, colon));
      bool was_quoted = false;
      std::string val = cred_yaml::consumeYamlScalarWithContinuations(
          lines, idx, refs_indent, trimmed.substr(colon + 1), was_quoted, true);
      if (!key.empty() && !val.empty()) {
        refs[std::move(key)] = std::move(val);
      }
    }
  }
  return refs;
}

std::optional<ResolvedCredential> CredentialStore::resolveFromEnvLayers(std::string_view ref) const {
  if (managed_file_only_ || ref.empty()) return std::nullopt;

  // 2) 进程环境变量
  if (std::string env_val = getEnvValue(ref); !env_val.empty()) {
    return ResolvedCredential{SecretString(std::move(env_val)), CredentialSource::ProcessEnv};
  }

  // 3) <project_cwd>/.env
  if (project_cwd_.has_value()) {
    if (auto txt = readTextFile(*project_cwd_ / ".env"); txt.has_value()) {
      auto map = parseDotEnv(*txt);
      if (auto it = map.find(std::string(ref)); it != map.end() && !it->second.empty()) {
        return ResolvedCredential{SecretString(std::move(it->second)), CredentialSource::ProjectDotEnv};
      }
    }
  }

  // 4) $DSH_HOME/.env
  if (auto txt = readTextFile(dsh_home_ / ".env"); txt.has_value()) {
    auto map = parseDotEnv(*txt);
    if (auto it = map.find(std::string(ref)); it != map.end() && !it->second.empty()) {
      return ResolvedCredential{SecretString(std::move(it->second)), CredentialSource::HomeDotEnv};
    }
  }

  return std::nullopt;
}

Result<std::optional<ResolvedCredential>> CredentialStore::resolve(std::string_view ref) const {
  if (ref.empty()) {
    return std::optional<ResolvedCredential>{std::nullopt};
  }
  // 1) 托管凭据 YAML 文件（最高优先级；managedFileOnly 模式下到此结束，不串读环境变量或 .env）
  auto managed = readManagedRefs();
  if (!managed) return managed.error();
  if (auto it = managed.value().find(std::string(ref)); it != managed.value().end()) {
    return std::optional<ResolvedCredential>{
        ResolvedCredential{SecretString(it->second), CredentialSource::ManagedFile}};
  }
  return resolveFromEnvLayers(ref);
}

std::string CredentialStore::maskSecretPreview(std::string_view secret) {
  size_t prov_end = 0;
  for (size_t i = 0; i < secret.size(); ++i) {
    if (secret[i] == '-' || secret[i] == '_') {
      prov_end = i + 1;
      break;
    }
  }
  const ptrdiff_t hidden = static_cast<ptrdiff_t>(secret.size()) -
                           static_cast<ptrdiff_t>(prov_end) - 5 - 4;
  std::string out;
  if (hidden < 8) {
    const size_t dots = std::min<size_t>(secret.size(), 16);
    for (size_t i = 0; i < dots; ++i) out.append("•");
    return out;
  }
  // 前后截取点对齐到 UTF-8 字符边界，避免掩码截断多字节字符
  auto alignDown = [&](size_t pos) {
    while (pos > 0 && pos < secret.size() && (static_cast<unsigned char>(secret[pos]) & 0xC0u) == 0x80u) --pos;
    return pos;
  };
  out.append(secret.substr(0, alignDown(prov_end + 5)));
  const size_t dots = std::min<size_t>(static_cast<size_t>(hidden), 16);
  for (size_t i = 0; i < dots; ++i) out.append("•");
  out.append(secret.substr(alignDown(secret.size() - 4)));
  return out;
}

Result<CredentialStatusInfo> CredentialStore::describe(std::string_view ref) const {
  auto res = resolve(ref);
  if (!res) return res.error();
  CredentialStatusInfo info;
  if (!res.value().has_value() || res.value()->secret.empty()) {
    info.configured = false;
    return info;
  }
  info.configured = true;
  info.source = res.value()->source;
  if (info.source == CredentialSource::ManagedFile) {
    info.masked = maskSecretPreview(res.value()->secret.expose());
    info.has_env_fallback = resolveFromEnvLayers(ref).has_value();
  } else {
    info.has_env_fallback = true;
  }
  return info;
}

Result<std::vector<std::string>> CredentialStore::listManagedRefs() const {
  auto managed = readManagedRefs();
  if (!managed) return managed.error();
  std::vector<std::string> keys;
  keys.reserve(managed.value().size());
  for (const auto& [k, _] : managed.value()) {
    keys.push_back(k);
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

bool CredentialStore::isValidRefName(std::string_view ref) noexcept {
  if (ref.empty()) return false;
  const char first = ref.front();
  const bool first_ok =
      (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_';
  if (!first_ok) return false;
  for (size_t i = 1; i < ref.size(); ++i) {
    const char c = ref[i];
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_';
    if (!ok) return false;
  }
  return true;
}

bool CredentialStore::isValidRecordKey(std::string_view key) noexcept {
  const size_t slash = key.find('/');
  if (slash == std::string_view::npos || key.find('/', slash + 1) != std::string_view::npos) {
    return false;
  }
  auto isValidSeg = [](std::string_view seg) noexcept -> bool {
    if (seg.empty()) return false;
    if (seg.front() < 'a' || seg.front() > 'z') return false;
    for (size_t i = 1; i < seg.size(); ++i) {
      const char c = seg[i];
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    }
    return true;
  };
  return isValidSeg(key.substr(0, slash)) && isValidSeg(key.substr(slash + 1));
}

std::string CredentialStore::normalizeCredentialKeySegment(std::string_view raw) {
  std::string out;
  out.reserve(raw.size() + 2);
  for (char c : raw) {
    if (c >= 'A' && c <= 'Z') {
      out.push_back(static_cast<char>(c - 'A' + 'a'));
    } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
      out.push_back(c);
    } else {
      if (out.empty() || out.back() != '-') out.push_back('-');
    }
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  while (!out.empty() && out.front() == '-') out.erase(out.begin());
  if (out.empty()) return "default";
  if (out.front() < 'a' || out.front() > 'z') out.insert(out.begin(), 's');
  return out;
}

Result<void> CredentialStore::setRef(std::string_view ref, std::string_view secret_value) {
  if (!isValidRefName(ref)) {
    return Error::make(ErrorDomain::Credential, "INVALID_REF",
                       "Credential ref must match ^[A-Za-z_][A-Za-z0-9_]*$: " + std::string(ref));
  }
  if (secret_value.empty()) {
    return Error::make(ErrorDomain::Credential, "EMPTY_SECRET",
                       "Credential ref value must not be empty");
  }
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto lock = FileLock::acquire(file_path_, 30'000);
  if (!lock) return lock.error();

  const std::string encoded_key = cred_yaml::formatYamlRefKey(ref);
  auto existing_res = readValidatedDocument();
  if (!existing_res) return existing_res.error();
  auto existing = std::move(existing_res.value());
  if (!existing.has_value()) {
    std::string doc = "version: 1\nrefs:\n  " + encoded_key + ": " +
                      cred_yaml::quoteYamlDouble(secret_value) + "\n";
    return writeFileAtomic(file_path_, doc, true);
  }

  auto lines = cred_yaml::splitDocumentLines(*existing);
  expandFlowRefsSection(lines);
  bool has_version = false;
  for (const auto& l : lines) {
    if (l.starts_with("version:")) {
      has_version = true;
      break;
    }
  }
  if (!has_version) {
    lines.insert(lines.begin(), "version: 1");
  }

  bool found_refs_section = false;
  size_t refs_indent = 0;
  bool replaced = false;
  size_t insert_at = lines.size();

  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& l = lines[i];
    size_t indent = 0;
    while (indent < l.size() && l[indent] == ' ') ++indent;
    std::string_view t = std::string_view(l).substr(indent);
    if (t.empty() || t.front() == '#') continue;

    if (indent == 0) {
      if (found_refs_section) {
        insert_at = i;
        break;
      }
      if (cred_yaml::isTopLevelSectionHeader(t, "refs")) {
        lines[i] = "refs:";
        found_refs_section = true;
        refs_indent = 0;
        insert_at = lines.size();
      }
    } else if (found_refs_section) {
      if (refs_indent == 0) refs_indent = indent;
      if (indent != refs_indent) continue;
      if (auto kv = cred_yaml::splitYamlKeyValue(t); kv.has_value() && kv->first == ref) {
        const size_t cont_end = cred_yaml::findYamlEntryContinuationEnd(lines, i + 1, refs_indent);
        lines[i] = std::string(refs_indent, ' ') + encoded_key + ": " + cred_yaml::quoteYamlDouble(secret_value);
        if (cont_end > i + 1) {
          lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i + 1),
                      lines.begin() + static_cast<std::ptrdiff_t>(cont_end));
        }
        replaced = true;
        break;
      }
    }
  }

  const std::string formatted = std::string(refs_indent > 0 ? refs_indent : 2, ' ') +
                                encoded_key + ": " + cred_yaml::quoteYamlDouble(secret_value);
  if (!found_refs_section) {
    lines.push_back("refs:");
    lines.push_back(formatted);
  } else if (!replaced) {
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), formatted);
  }

  std::string out;
  for (const auto& l : lines) {
    out.append(l);
    out.push_back('\n');
  }
  return writeFileAtomic(file_path_, out, true);
}

Result<void> CredentialStore::unsetRef(std::string_view ref) {
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto lock = FileLock::acquire(file_path_, 30'000);
  if (!lock) return lock.error();

  auto existing_res = readValidatedDocument();
  if (!existing_res) return existing_res.error();
  auto existing = std::move(existing_res.value());
  if (!existing.has_value()) return Result<void>::success();

  auto lines = cred_yaml::splitDocumentLines(*existing);
  expandFlowRefsSection(lines);
  std::vector<std::string> out_lines;
  bool in_refs = false;
  size_t refs_indent = 0;
  size_t refs_header_out_idx = std::string::npos;
  bool refs_has_remaining = false;
  bool removed_any = false;

  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    size_t indent = 0;
    while (indent < line.size() && line[indent] == ' ') ++indent;
    std::string_view t = std::string_view(line).substr(indent);

    if (!t.empty() && t.front() != '#') {
      if (indent == 0) {
        in_refs = cred_yaml::isTopLevelSectionHeader(t, "refs");
        refs_indent = 0;
        if (in_refs) refs_header_out_idx = out_lines.size();
      } else if (in_refs) {
        if (refs_indent == 0) refs_indent = indent;
        if (indent == refs_indent) {
          auto kv = cred_yaml::splitYamlKeyValue(t);
          if (kv.has_value() && kv->first == ref) {
            removed_any = true;
            i = cred_yaml::findYamlEntryContinuationEnd(lines, i + 1, refs_indent) - 1;
            continue;
          }
          refs_has_remaining = true;
        }
      }
    }
    out_lines.push_back(line);
  }

  if (!removed_any) return Result<void>::success();
  if (!refs_has_remaining && refs_header_out_idx < out_lines.size()) {
    out_lines.erase(out_lines.begin() + static_cast<std::ptrdiff_t>(refs_header_out_idx));
  }
  std::string out;
  for (const auto& l : out_lines) {
    out.append(l);
    out.push_back('\n');
  }
  return writeFileAtomic(file_path_, out, true);
}

Result<std::optional<CredentialStore::GrantPayload>> CredentialStore::readGrantRecord(
    std::string_view key) const {
  auto json_res = readGrantJsonRecord(key);
  if (!json_res) return json_res.error();
  if (!json_res.value().has_value() || !json_res.value()->is_object()) {
    return std::optional<GrantPayload>{std::nullopt};
  }
  GrantPayload out;
  for (auto it = json_res.value()->begin(); it != json_res.value()->end(); ++it) {
    if (it.value().is_string()) out[it.key()] = it.value().get<std::string>();
    else if (it.value().is_number_integer()) out[it.key()] = std::to_string(it.value().get<int64_t>());
    else if (it.value().is_boolean()) out[it.key()] = it.value().get<bool>() ? "true" : "false";
  }
  return std::optional<GrantPayload>{std::move(out)};
}

Result<std::optional<nlohmann::json>> CredentialStore::readGrantJsonRecord(std::string_view key) const {
  if (key.empty()) return std::optional<nlohmann::json>{std::nullopt};
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto text_res = readValidatedDocument();
  if (!text_res) return text_res.error();
  if (!text_res.value().has_value()) return std::optional<nlohmann::json>{std::nullopt};
  return cred_yaml::parseGrantJsonRecordFromText(*text_res.value(), key);
}

Result<void> CredentialStore::writeGrantRecord(std::string_view key, const GrantPayload& payload) {
  nlohmann::json obj = nlohmann::json::object();
  for (const auto& [k, v] : payload) {
    if (k == "version" && isUnsignedIntegerLiteral(v)) {
      try {
        obj[k] = std::stoll(v);
      } catch (...) {
        obj[k] = v;
      }
    } else {
      obj[k] = v;
    }
  }
  return writeGrantJsonRecord(key, obj);
}

Result<void> CredentialStore::writeGrantJsonRecord(std::string_view key, const nlohmann::json& payload) {
  if (!isValidRecordKey(key)) {
    return Error::make(ErrorDomain::Credential, "INVALID_RECORD_KEY",
                       "Grant record key must match '<scope>/<id>' with ^[a-z][a-z0-9-]*$ segments: " +
                           std::string(key));
  }
  if (!payload.is_object()) {
    return Error::make(ErrorDomain::Credential, "INVALID_RECORD_PAYLOAD",
                       "Grant record payload must be a JSON object");
  }
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto lock = FileLock::acquire(file_path_, 30'000);
  if (!lock) return lock.error();

  auto existing_res = readValidatedDocument();
  if (!existing_res) return existing_res.error();
  const std::string next_doc =
      cred_yaml::patchRecordsSection(std::move(existing_res.value()), key, &payload);
  return writeFileAtomic(file_path_, next_doc, true);
}

Result<void> CredentialStore::modifyGrantJsonRecord(
    std::string_view key,
    std::function<Result<std::optional<nlohmann::json>>(const std::optional<nlohmann::json>& current)> fn) {
  if (!isValidRecordKey(key)) {
    return Error::make(ErrorDomain::Credential, "INVALID_RECORD_KEY",
                       "Grant record key must match '<scope>/<id>' with ^[a-z][a-z0-9-]*$ segments: " +
                           std::string(key));
  }
  if (!fn) {
    return Error::make(ErrorDomain::Internal, "INVALID_MODIFIER",
                       "Grant record modifier callback must not be empty");
  }
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  // 单次 30s 文件锁内读取最新磁盘记录并交付回调决策：无变化零落盘，彻底规避同线程重入锁死锁
  auto lock = FileLock::acquire(file_path_, 30'000);
  if (!lock) return lock.error();

  auto existing_res = readValidatedDocument();
  if (!existing_res) return existing_res.error();
  auto existing = std::move(existing_res.value());
  std::optional<nlohmann::json> current;
  if (existing.has_value()) {
    current = cred_yaml::parseGrantJsonRecordFromText(*existing, key);
  }

  auto next_res = fn(current);
  if (!next_res) return next_res.error();
  const auto& next_opt = next_res.value();

  if (!next_opt.has_value()) {
    if (!existing.has_value()) return Result<void>::success();
    bool modified = false;
    const std::string next_doc = cred_yaml::patchRecordsSection(std::move(existing), key, nullptr, &modified);
    if (!modified) return Result<void>::success();
    return writeFileAtomic(file_path_, next_doc, true);
  }

  if (!next_opt->is_object()) {
    return Error::make(ErrorDomain::Credential, "INVALID_RECORD_PAYLOAD",
                       "Grant record payload must be a JSON object");
  }
  if (current.has_value() && *current == *next_opt) {
    return Result<void>::success();
  }

  const std::string next_doc = cred_yaml::patchRecordsSection(std::move(existing), key, &(*next_opt));
  return writeFileAtomic(file_path_, next_doc, true);
}

Result<void> CredentialStore::deleteRecord(std::string_view key) {
  if (key.empty()) return Result<void>::success();
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto lock = FileLock::acquire(file_path_, 30'000);
  if (!lock) return lock.error();

  auto existing_res = readValidatedDocument();
  if (!existing_res) return existing_res.error();
  auto existing = std::move(existing_res.value());
  if (!existing.has_value()) return Result<void>::success();

  bool modified = false;
  const std::string next_doc = cred_yaml::patchRecordsSection(std::move(existing), key, nullptr, &modified);
  if (!modified) return Result<void>::success();
  return writeFileAtomic(file_path_, next_doc, true);
}

Result<std::optional<std::string>> CredentialStore::readApiKeyRecord(std::string_view key) const {
  if (key.empty()) return std::optional<std::string>{std::nullopt};
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto text_res = readValidatedDocument();
  if (!text_res) return text_res.error();
  if (!text_res.value().has_value()) return std::optional<std::string>{std::nullopt};
  return cred_yaml::parseApiKeyRecordFromText(*text_res.value(), key);
}

Result<CredentialStore::ApiKeyEnvMap> CredentialStore::readApiKeyRecordEnv(std::string_view key) const {
  if (key.empty()) return ApiKeyEnvMap{};
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto text_res = readValidatedDocument();
  if (!text_res) return text_res.error();
  if (!text_res.value().has_value()) return ApiKeyEnvMap{};
  auto fields = cred_yaml::parseApiKeyRecordFields(*text_res.value(), key);
  if (!fields.has_value()) return ApiKeyEnvMap{};
  return fields->env;
}

Result<std::optional<CredentialStore::ApiKeyRecordView>> CredentialStore::readApiKeyRecordFields(
    std::string_view key) const {
  if (key.empty()) return std::optional<ApiKeyRecordView>{std::nullopt};
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto text_res = readValidatedDocument();
  if (!text_res) return text_res.error();
  if (!text_res.value().has_value()) return std::optional<ApiKeyRecordView>{std::nullopt};
  auto fields = cred_yaml::parseApiKeyRecordFields(*text_res.value(), key);
  if (!fields.has_value()) return std::optional<ApiKeyRecordView>{std::nullopt};
  ApiKeyRecordView out;
  out.key = fields->key;
  out.env = fields->env;
  return std::optional<ApiKeyRecordView>(std::move(out));
}

Result<void> CredentialStore::writeApiKeyRecordFields(std::string_view key, std::optional<std::string> secret,
                                                      const ApiKeyEnvMap& env) {
  if (!isValidRecordKey(key)) {
    return Error::make(ErrorDomain::Credential, "INVALID_RECORD_KEY",
                       "Record key must match '<scope>/<id>' with ^[a-z][a-z0-9-]*$ segments: " +
                           std::string(key));
  }
  if (secret.has_value() && secret->empty()) {
    return Error::make(ErrorDomain::Credential, "INVALID_API_KEY", "API key must not be empty");
  }
  auto perm = assertOwnerOnly();
  if (!perm) return perm.error();

  auto lock = FileLock::acquire(file_path_, 30'000);
  if (!lock) return lock.error();

  auto existing_res = readValidatedDocument();
  if (!existing_res) return existing_res.error();
  std::optional<std::string_view> secret_view;
  if (secret.has_value()) secret_view = std::string_view(*secret);
  const std::string next_doc = cred_yaml::patchApiKeyRecordFull(std::move(existing_res.value()), key, true,
                                                                 secret_view, env);
  return writeFileAtomic(file_path_, next_doc, true);
}

Result<void> CredentialStore::writeApiKeyRecord(std::string_view key, std::string_view secret,
                                                const ApiKeyEnvMap& env) {
  return writeApiKeyRecordFields(key, std::string(secret), env);
}

}  // namespace dsh::compat
