#include "exec/tools/office_tools.h"
#include "exec/tools/office_sheet_helpers.h"
#include "exec/tools/tool_registrars.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/xlsx_reader.h"
#include "exec/runtime/shell_probe.h"
#include "exec/world/local_world.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace dsh::exec {

namespace {

constexpr size_t kMaxOfficeInputBytes = 50u * 1024u * 1024u;
constexpr uint64_t kMaxOutputStoreBytes = 512ull * 1024ull * 1024ull;
constexpr int64_t kOutputRetentionMs = 24ll * 60ll * 60ll * 1000ll;
constexpr size_t kMaxRenderImages = 20;
constexpr size_t kMaxSinglePngBytes = 16u * 1024u * 1024u;

std::mutex& officeOutputStoreMutex() {
  static std::mutex m;
  return m;
}

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string extractLowerExtension(std::string_view path_str) {
  const size_t slash = path_str.find_last_of("\\/");
  const std::string_view leaf =
      slash == std::string_view::npos ? path_str : path_str.substr(slash + 1);
  const size_t dot = leaf.rfind('.');
  if (dot == std::string_view::npos || dot + 1 >= leaf.size()) return {};
  return lowerAscii(leaf.substr(dot + 1));
}

std::string extractFileStem(std::string_view path_str) {
  const size_t slash = path_str.find_last_of("\\/");
  std::string_view leaf =
      slash == std::string_view::npos ? path_str : path_str.substr(slash + 1);
  const size_t dot = leaf.rfind('.');
  if (dot != std::string_view::npos && dot > 0) leaf = leaf.substr(0, dot);
  std::string out;
  for (unsigned char c : leaf) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.') out.push_back(static_cast<char>(c));
    else out.push_back('_');
  }
  return out.empty() ? "document" : out;
}

enum class OfficeFamily : uint8_t { Unknown = 0, Word, Excel, PowerPoint, Pdf };

OfficeFamily classifyOfficeExtension(std::string_view ext) noexcept {
  if (ext == "doc" || ext == "docx" || ext == "odt") return OfficeFamily::Word;
  if (ext == "xls" || ext == "xlsx" || ext == "ods") return OfficeFamily::Excel;
  if (ext == "ppt" || ext == "pptx" || ext == "odp") return OfficeFamily::PowerPoint;
  if (ext == "pdf") return OfficeFamily::Pdf;
  return OfficeFamily::Unknown;
}

bool isValidConvertFormat(OfficeFamily fam, std::string_view fmt) noexcept {
  switch (fam) {
    case OfficeFamily::Word:
      return fmt == "pdf" || fmt == "docx" || fmt == "odt" || fmt == "txt";
    case OfficeFamily::Excel:
      return fmt == "pdf" || fmt == "xlsx" || fmt == "ods" || fmt == "csv";
    case OfficeFamily::PowerPoint:
      return fmt == "pdf" || fmt == "pptx" || fmt == "odp";
    default:
      return false;
  }
}

void sweepStaleOfficeScratchOnce(const std::filesystem::path& base_root) {
  static std::once_flag s_once;
  std::call_once(s_once, [&]() {
    std::error_code ec;
    const auto native_base = compat::toNativeLongPath(base_root);
    if (!std::filesystem::exists(native_base, ec) || ec) return;
    const int64_t now_ms = nowEpochMs();
    for (const auto& entry : std::filesystem::directory_iterator(
             native_base, std::filesystem::directory_options::skip_permission_denied, ec)) {
      std::error_code dec;
      if (!entry.is_directory(dec) || dec) continue;
      const std::string leaf = utf::wideToUtf8(entry.path().filename().wstring());
      if (!leaf.starts_with("scratch-")) continue;
      const auto ftime = entry.last_write_time(dec);
      if (dec) continue;
      const auto sys_tp = std::chrono::time_point_cast<std::chrono::milliseconds>(
          ftime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
      const int64_t mtime_ms = static_cast<int64_t>(sys_tp.time_since_epoch().count());
      if (now_ms - mtime_ms > kOutputRetentionMs) {
        std::filesystem::remove_all(entry.path(), dec);
      }
    }
  });
}

struct ScratchDirGuard {
  std::filesystem::path dir;
  explicit ScratchDirGuard(const std::filesystem::path& base_root) {
    sweepStaleOfficeScratchOnce(base_root);
    dir = base_root / ("scratch-" + crypto::randomUuidV4());
    std::error_code ec;
    std::filesystem::create_directories(compat::toNativeLongPath(dir), ec);
  }
  ~ScratchDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(compat::toNativeLongPath(dir), ec);
  }
};

std::string buildFileUriFromPath(const std::filesystem::path& p) {
  std::string u8 = utf::wideToUtf8(compat::stripNativeLongPathPrefix(p).wstring());
  for (char& c : u8) {
    if (c == '\\') c = '/';
  }
  if (!u8.empty() && u8.front() != '/') u8.insert(u8.begin(), '/');
  return "file://" + u8;
}

std::string shellQuoteHostArg(std::string_view arg) {
#if defined(_WIN32)
  const auto kind = detectHostShellRuntime().kind;
  if (kind == ShellKind::Pwsh7 || kind == ShellKind::PowerShell5) {
    // PowerShell 单引号字面量转义：仅将单引号双写为 ''，避免 $ / ` / % 被展开
    std::string out = "'";
    for (char c : arg) {
      if (c == '\'') out += "''";
      else out.push_back(c);
    }
    out.push_back('\'');
    return out;
  }
  std::string out = "\"";
  for (char c : arg) {
    if (c == '"') out += "\\\"";
    else out.push_back(c);
  }
  out.push_back('"');
  return out;
#else
  std::string out = "'";
  for (char c : arg) {
    if (c == '\'') out += "'\\''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
#endif
}

std::string formatHostExecutable(std::string_view exe_path) {
#if defined(_WIN32)
  const auto kind = detectHostShellRuntime().kind;
  if (kind == ShellKind::Pwsh7 || kind == ShellKind::PowerShell5) {
    return "& " + shellQuoteHostArg(exe_path);
  }
#endif
  return shellQuoteHostArg(exe_path);
}

std::string findExecutableOnHost(std::initializer_list<const char*> candidates) {
#if defined(_WIN32)
  for (const char* name : candidates) {
    const std::wstring wname = utf::utf8ToWide(name);
    wchar_t buf[MAX_PATH]{};
    if (SearchPathW(nullptr, wname.c_str(), L".exe", MAX_PATH, buf, nullptr) > 0) {
      return utf::wideToUtf8(buf);
    }
  }
  const char* win_fallbacks[] = {
      "C:\\Program Files\\LibreOffice\\program\\soffice.exe",
      "C:\\Program Files (x86)\\LibreOffice\\program\\soffice.exe",
  };
  for (const char* fb : win_fallbacks) {
    for (const char* c : candidates) {
      if (std::string_view(c).find("soffice") != std::string_view::npos) {
        std::error_code ec;
        if (std::filesystem::exists(fb, ec) && !ec) return fb;
      }
    }
  }
  return {};
#else
  const char* path_env = std::getenv("PATH");
  if (!path_env) return {};
  const std::string_view pv(path_env);
  for (const char* name : candidates) {
    size_t start = 0;
    while (start <= pv.size()) {
      const size_t sep = pv.find(':', start);
      const std::string_view dir =
          (sep == std::string_view::npos) ? pv.substr(start) : pv.substr(start, sep - start);
      if (!dir.empty()) {
        std::filesystem::path p = std::filesystem::path(std::string(dir)) / name;
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec) && !ec) {
          return p.string();
        }
      }
      if (sep == std::string_view::npos) break;
      start = sep + 1;
    }
  }
  return {};
#endif
}

Result<agent::ProcessResult> runHostToolProcess(const std::filesystem::path& scratch_dir,
                                                const std::string& command,
                                                std::stop_token stop) {
  LocalWorld host_runner(scratch_dir, agent::SandboxMode::DangerFullAccess);
  agent::ProcessRequest req;
  req.command = command;
  req.cwd = utf::wideToUtf8(scratch_dir.wstring());
  req.timeout_ms = 60'000;
  req.max_output_bytes = 256u * 1024u;
  req.allow_network = false;
  return host_runner.runCommand(req, stop);
}

bool readPngDimensions(std::span<const uint8_t> bytes, int& out_w, int& out_h) noexcept {
  static constexpr uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (bytes.size() < 24 || std::memcmp(bytes.data(), kSig, 8) != 0) return false;
  if (std::memcmp(bytes.data() + 12, "IHDR", 4) != 0) return false;
  const uint32_t w = (static_cast<uint32_t>(bytes[16]) << 24) |
                     (static_cast<uint32_t>(bytes[17]) << 16) |
                     (static_cast<uint32_t>(bytes[18]) << 8) |
                     static_cast<uint32_t>(bytes[19]);
  const uint32_t h = (static_cast<uint32_t>(bytes[20]) << 24) |
                     (static_cast<uint32_t>(bytes[21]) << 16) |
                     (static_cast<uint32_t>(bytes[22]) << 8) |
                     static_cast<uint32_t>(bytes[23]);
  if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
  out_w = static_cast<int>(w);
  out_h = static_cast<int>(h);
  return true;
}

void enforceOfficeOutputStoreQuotaLocked(const std::filesystem::path& outputs_root) {
  std::error_code ec;
  if (!std::filesystem::exists(compat::toNativeLongPath(outputs_root), ec) || ec) return;

  struct StoredItem {
    std::filesystem::path path;
    uint64_t bytes = 0;
    int64_t mtime_ms = 0;
  };
  std::vector<StoredItem> items;
  uint64_t total_bytes = 0;
  const int64_t now_ms = nowEpochMs();

  for (std::filesystem::recursive_directory_iterator it(
           compat::toNativeLongPath(outputs_root),
           std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    std::error_code fec;
    if (!it->is_regular_file(fec) || fec) continue;
    const auto ftime = it->last_write_time(fec);
    int64_t mtime_ms = now_ms;
    if (!fec) {
      const auto sys_tp = std::chrono::time_point_cast<std::chrono::milliseconds>(
          ftime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
      mtime_ms = static_cast<int64_t>(sys_tp.time_since_epoch().count());
    }
    if (now_ms - mtime_ms > kOutputRetentionMs) {
      std::filesystem::remove(it->path(), fec);
      continue;
    }
    const uint64_t sz = it->file_size(fec);
    if (!fec) {
      items.push_back({it->path(), sz, mtime_ms});
      total_bytes += sz;
    }
  }

  if (total_bytes <= kMaxOutputStoreBytes) return;
  std::sort(items.begin(), items.end(), [](const StoredItem& a, const StoredItem& b) {
    return a.mtime_ms < b.mtime_ms;
  });
  for (const auto& item : items) {
    if (total_bytes <= kMaxOutputStoreBytes) break;
    std::error_code rec;
    if (std::filesystem::remove(item.path, rec) && !rec) {
      total_bytes = (total_bytes > item.bytes) ? (total_bytes - item.bytes) : 0;
    }
  }
}

Result<std::pair<std::filesystem::path, uint64_t>> commitToOfficeOutputStore(
    const std::filesystem::path& dsh_home,
    std::string_view session_id,
    std::string_view desired_filename,
    const std::filesystem::path& produced_file) {
  std::scoped_lock lk(officeOutputStoreMutex());
  const std::filesystem::path outputs_root = dsh_home / "office-kit" / "outputs";
  const std::string owner_seg = compat::encodeSegment(session_id.empty() ? "default" : session_id);
  const std::filesystem::path owner_dir = outputs_root / utf::utf8ToWide(owner_seg);

  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(owner_dir), ec);
  enforceOfficeOutputStoreQuotaLocked(outputs_root);

  const std::filesystem::path dst =
      owner_dir / utf::utf8ToWide(crypto::randomUuidV4().substr(0, 8) + "-" + std::string(desired_filename));
  std::filesystem::copy_file(compat::toNativeLongPath(produced_file),
                             compat::toNativeLongPath(dst),
                             std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "OFFICE_OUTPUT_SAVE_FAILED",
                       "Failed saving converted output file: " + ec.message());
  }
  const uint64_t sz = static_cast<uint64_t>(std::filesystem::file_size(compat::toNativeLongPath(dst), ec));
  enforceOfficeOutputStoreQuotaLocked(outputs_root);
  return std::pair<std::filesystem::path, uint64_t>{
      compat::stripNativeLongPathPrefix(dst), ec ? uint64_t{0} : sz};
}

Result<std::filesystem::path> runSofficeConvert(const std::filesystem::path& scratch_dir,
                                                const std::filesystem::path& src_file,
                                                std::string_view target_ext,
                                                std::stop_token stop) {
  const std::string soffice = findExecutableOnHost({"soffice", "libreoffice"});
  if (soffice.empty()) {
    return Error::make(
        ErrorDomain::Tool, "OFFICE_CONVERTER_UNAVAILABLE",
        "LibreOffice ('soffice') is not installed on this host. Tell the user this operation is unavailable; "
        "do not substitute npx or unrequested converters.");
  }

  const std::filesystem::path profile_dir = scratch_dir / "lo-profile";
  const std::filesystem::path out_dir = scratch_dir / "lo-out";
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(profile_dir), ec);
  std::filesystem::create_directories(compat::toNativeLongPath(out_dir), ec);

  const std::string user_inst = "-env:UserInstallation=" + buildFileUriFromPath(profile_dir);
  const std::string cmd =
      formatHostExecutable(soffice) + " --headless --norestore --nolockcheck --nodefault " +
      shellQuoteHostArg(user_inst) + " --convert-to " + shellQuoteHostArg(target_ext) +
      " --outdir " + shellQuoteHostArg(utf::wideToUtf8(out_dir.wstring())) + " " +
      shellQuoteHostArg(utf::wideToUtf8(src_file.wstring()));

  auto pr = runHostToolProcess(scratch_dir, cmd, stop);
  if (!pr) return pr.error();
  if (pr->timed_out) {
    return Error::make(ErrorDomain::Tool, "OFFICE_TIMEOUT", "Document conversion timed out after 60s");
  }

  const std::string want_ext = "." + lowerAscii(target_ext);
  for (const auto& entry : std::filesystem::directory_iterator(compat::toNativeLongPath(out_dir), ec)) {
    if (entry.is_regular_file(ec)) {
      const std::string ext = lowerAscii(utf::wideToUtf8(entry.path().extension().wstring()));
      if (ext == want_ext) return entry.path();
    }
  }
  return Error::make(ErrorDomain::Tool, "OFFICE_CONVERSION_FAILED",
                     "LibreOffice exited (code " + std::to_string(pr->exit_code) +
                         ") without producing ." + std::string(target_ext) + ": " +
                         utf::truncateUtf8Safe(pr->stderr_text.empty() ? pr->stdout_text : pr->stderr_text, 240, "…"));
}

// ---- 1. document_render ----
class OfficeRenderTool final : public agent::ITool {
public:
  explicit OfficeRenderTool(std::shared_ptr<agent::IExecutionWorld> default_world)
      : default_world_(std::move(default_world)) {}

  llm::ToolSchema schema() const override {
    return {
        "document_render",
        "Render document pages, slides, or worksheet areas as images you can inspect visually.",
        {{"type", "object"},
         {"additionalProperties", false},
         {"properties",
          {{"input",
            {{"type", "string"},
             {"description", "Path to doc, docx, odt, xls, xlsx, ods, ppt, pptx, odp, or pdf; not modified."}}},
           {"pages",
            {{"type", "array"},
             {"items", {{"type", "integer"}}},
             {"description", "Distinct 1-based pages or slides; omit for first pages (up to 20)."}}},
           {"sheet", {{"type", "string"}, {"description", "Worksheet name for spreadsheets."}}},
           {"range", {{"type", "string"}, {"description", "A1 range such as A1:H40; requires sheet."}}},
           {"dpi", {{"type", "integer"}, {"description", "Resolution from 24 to 600; default 144."}}}}},
         {"required", nlohmann::json::array({"input"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.preset != "minimal" && act.loaded_skills.contains("office");
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string in = args.value("input", std::string{});
    return {"read", "渲染办公文档", in, in};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!ctx.model_supports_images) {
      return {"MODEL_DOES_NOT_SUPPORT_IMAGES: Current model route does not accept image inputs.", true};
    }
    if (!ctx.attachments) {
      return {"TOOL_CONTEXT_UNAVAILABLE: AttachmentStore is not mounted.", true};
    }
    auto world = ctx.world ? ctx.world : default_world_;
    if (!world) return {"TOOL_CONTEXT_UNAVAILABLE: Workspace world unavailable", true};

    const std::string input = args.value("input", std::string{});
    const std::string ext = extractLowerExtension(input);
    const OfficeFamily fam = classifyOfficeExtension(ext);
    if (fam == OfficeFamily::Unknown) {
      return {"OFFICE_INVALID_FORMAT: Unsupported input extension for document_render: " + input, true};
    }

    const int dpi = std::clamp(args.value("dpi", 144), 24, 600);
    const std::string sheet_arg = args.value("sheet", std::string{});
    const std::string range_arg = args.value("range", std::string{});
    if (!range_arg.empty() && sheet_arg.empty()) {
      return {"OFFICE_INVALID_ARGS: 'range' requires 'sheet' to be specified", true};
    }
    if ((!sheet_arg.empty() || !range_arg.empty()) && fam != OfficeFamily::Excel) {
      return {"OFFICE_INVALID_ARGS: 'sheet' and 'range' are only supported for spreadsheets", true};
    }
    std::optional<detail::A1Range> parsed_range;
    if (!range_arg.empty()) {
      auto pr = detail::parseA1Range(range_arg);
      if (!pr) return {pr.error().code + ": " + pr.error().message, true};
      parsed_range = *pr;
    }

    std::set<int> requested_pages;
    if (args.contains("pages") && args["pages"].is_array()) {
      for (const auto& p : args["pages"]) {
        if (!p.is_number_integer() || p.get<int>() < 1) {
          return {"OFFICE_INVALID_ARGS: 'pages' must contain positive 1-based integers", true};
        }
        requested_pages.insert(p.get<int>());
      }
      if (requested_pages.size() > kMaxRenderImages) {
        return {"OFFICE_OUTPUT_TOO_LARGE: Requested page count exceeds 20-image limit", true};
      }
    }

    auto resolved_path = world->resolveWorldPath(input, false);
    if (!resolved_path) return {resolved_path.error().code + ": " + resolved_path.error().message, true};
    auto src_bytes = world->readBinaryFile(input, kMaxOfficeInputBytes);
    if (!src_bytes) return {src_bytes.error().code + ": " + src_bytes.error().message, true};

    const std::filesystem::path home = ctx.dsh_home.empty() ? compat::resolveDshHome() : ctx.dsh_home;
    ScratchDirGuard scratch(home / "office-kit" / "tmp");
    const std::filesystem::path src_local = scratch.dir / utf::utf8ToWide("source." + ext);
    {
      std::ofstream ofs(compat::toNativeLongPath(src_local), std::ios::binary | std::ios::trunc);
      if (!ofs) return {"IO_WRITE_ERROR: Failed staging office source bytes", true};
      ofs.write(src_bytes->data(), static_cast<std::streamsize>(src_bytes->size()));
    }

    const std::vector<std::string> missing_fonts = detail::detectMissingFontsInOoxml(src_local, ext);

    std::filesystem::path pdf_path = src_local;
    if (fam != OfficeFamily::Pdf) {
      std::filesystem::path convert_input = src_local;
      if (ext == "xlsx" && (!sheet_arg.empty() || parsed_range.has_value())) {
        auto wb = compat::loadXlsxFile(src_local);
        if (!wb) return {wb.error().code + ": " + wb.error().message, true};
        auto sh = detail::findXlsxSheet(*wb, sheet_arg);
        if (!sh) return {sh.error().code + ": " + sh.error().message, true};
        const std::filesystem::path html_stage = scratch.dir / L"area.html";
        auto rendered_html = detail::renderXlsxAreaToHtml(**sh, parsed_range, html_stage);
        if (!rendered_html) return {rendered_html.error().code + ": " + rendered_html.error().message, true};
        convert_input = html_stage;
      }
      auto conv = runSofficeConvert(scratch.dir, convert_input, "pdf", ctx.stop);
      if (!conv) return {conv.error().code + ": " + conv.error().message, true};
      pdf_path = std::move(conv.value());
    }

    const std::filesystem::path img_dir = scratch.dir / "pages";
    std::error_code ec;
    std::filesystem::create_directories(compat::toNativeLongPath(img_dir), ec);

    const std::string pdftoppm = findExecutableOnHost({"pdftoppm"});
    const std::string mutool = pdftoppm.empty() ? findExecutableOnHost({"mutool"}) : std::string{};
    if (pdftoppm.empty() && mutool.empty()) {
      return {"OFFICE_RENDER_BACKEND_UNAVAILABLE: Neither 'pdftoppm' nor 'mutool' PDF page rasterizer is installed "
              "on this host. Tell the user visual page rendering is unavailable in this environment.",
              true};
    }

    std::vector<std::pair<int, std::filesystem::path>> rendered_files;
    if (!pdftoppm.empty()) {
      const int first_p = requested_pages.empty() ? 1 : *requested_pages.begin();
      const int last_p = requested_pages.empty() ? static_cast<int>(kMaxRenderImages) : *requested_pages.rbegin();
      const std::string prefix = utf::wideToUtf8((img_dir / "page").wstring());
      const std::string cmd =
          formatHostExecutable(pdftoppm) + " -png -r " + std::to_string(dpi) +
          " -f " + std::to_string(first_p) + " -l " + std::to_string(last_p) + " " +
          shellQuoteHostArg(utf::wideToUtf8(pdf_path.wstring())) + " " +
          shellQuoteHostArg(prefix);
      auto pr = runHostToolProcess(scratch.dir, cmd, ctx.stop);
      if (!pr || pr->exit_code != 0) {
        return {"OFFICE_RENDER_FAILED: pdftoppm failed to rasterize PDF pages", true};
      }
    } else {
      const std::string out_pat = utf::wideToUtf8((img_dir / "page-%d.png").wstring());
      std::string page_spec = "1-20";
      if (!requested_pages.empty()) {
        page_spec.clear();
        for (int p : requested_pages) {
          if (!page_spec.empty()) page_spec.push_back(',');
          page_spec += std::to_string(p);
        }
      }
      const std::string cmd =
          formatHostExecutable(mutool) + " draw -q -F png -r " + std::to_string(dpi) +
          " -o " + shellQuoteHostArg(out_pat) + " " +
          shellQuoteHostArg(utf::wideToUtf8(pdf_path.wstring())) + " " + page_spec;
      auto pr = runHostToolProcess(scratch.dir, cmd, ctx.stop);
      if (!pr || pr->exit_code != 0) {
        return {"OFFICE_RENDER_FAILED: mutool failed to rasterize PDF pages", true};
      }
    }

    for (const auto& entry : std::filesystem::directory_iterator(compat::toNativeLongPath(img_dir), ec)) {
      if (!entry.is_regular_file(ec)) continue;
      const std::string fn = utf::wideToUtf8(entry.path().stem().wstring());
      const size_t dash = fn.rfind('-');
      const int pno = (dash != std::string::npos) ? std::atoi(fn.substr(dash + 1).c_str()) : 1;
      if (!requested_pages.empty() && !requested_pages.contains(pno)) continue;
      rendered_files.emplace_back(std::max(1, pno), entry.path());
    }
    std::sort(rendered_files.begin(), rendered_files.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    if (rendered_files.size() > kMaxRenderImages) rendered_files.resize(kMaxRenderImages);
    if (rendered_files.empty()) {
      return {"OFFICE_RENDER_EMPTY: No matching pages produced for input document", true};
    }

    nlohmann::json images_json = nlohmann::json::array();
    agent::ToolResult tr;
    for (const auto& [page_no, png_fp] : rendered_files) {
      std::ifstream ifs(compat::toNativeLongPath(png_fp), std::ios::binary);
      std::vector<uint8_t> png_bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
      if (png_bytes.empty() || png_bytes.size() > kMaxSinglePngBytes) {
        return {"OFFICE_OUTPUT_TOO_LARGE: Rendered page exceeds single-image byte limit; lower dpi.", true};
      }
      int w = 0, h = 0;
      (void)readPngDimensions(png_bytes, w, h);
      auto put = ctx.attachments->putBytes(png_bytes);
      if (!put) return {put.error().code + ": " + put.error().message, true};

      const std::string canonical_id = compat::canonicalAttachmentId(*put);
      llm::ContentBlock blk;
      blk.type = llm::ContentBlock::Type::Image;
      blk.image_hash = canonical_id;
      blk.image_media_type = "image/png";
      blk.image_width = w;
      blk.image_height = h;
      blk.file_bytes = static_cast<int64_t>(png_bytes.size());
      tr.extra_blocks.push_back(std::move(blk));

      images_json.push_back({
          {"page", page_no},
          {"attachmentId", canonical_id},
          {"mediaType", "image/png"},
          {"bytes", static_cast<int64_t>(png_bytes.size())},
          {"width", w},
          {"height", h},
      });
    }

    nlohmann::json result_val = {
        {"operation", "render"},
        {"path", *resolved_path},
        {"pageCount", static_cast<int>(images_json.size())},
        {"dpi", dpi},
        {"images", std::move(images_json)},
        {"missingFonts", missing_fonts},
    };
    if (!sheet_arg.empty()) result_val["sheet"] = sheet_arg;
    if (!range_arg.empty()) result_val["range"] = range_arg;
    tr.output = "Rendered " + std::to_string(result_val["pageCount"].get<int>()) +
                " page(s) of " + *resolved_path + " at " + std::to_string(dpi) + " DPI.";
    if (ctx.for_program) tr.program_value = result_val;
    tr.meta = std::move(result_val);
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> default_world_;
};

// ---- 2. document_convert / document_recalculate 共享基类 ----
class OfficeFileProducerTool final : public agent::ITool {
public:
  OfficeFileProducerTool(std::shared_ptr<agent::IExecutionWorld> default_world, bool is_recalc)
      : default_world_(std::move(default_world)), is_recalc_(is_recalc) {}

  llm::ToolSchema schema() const override {
    if (is_recalc_) {
      return {
          "document_recalculate",
          "Recalculate spreadsheet formulas and save a temporary workbook in the private Office output store.",
          {{"type", "object"},
           {"additionalProperties", false},
           {"properties",
            {{"input", {{"type", "string"}, {"description", "Path to an xls, xlsx, or ods workbook; not modified."}}},
             {"format",
              {{"type", "string"},
               {"enum", nlohmann::json::array({"xlsx", "xls", "ods"})},
               {"description", "Output workbook format."}}}}},
           {"required", nlohmann::json::array({"input", "format"})}},
      };
    }
    return {
        "document_convert",
        "Convert an Office document to another format in the private Office output store (copy to workspace with shell if needed).",
        {{"type", "object"},
         {"additionalProperties", false},
         {"properties",
          {{"input",
            {{"type", "string"},
             {"description", "Path to doc, docx, odt, xls, xlsx, ods, ppt, pptx, or odp; not modified."}}},
           {"format",
            {{"type", "string"},
             {"enum", nlohmann::json::array({"pdf", "docx", "odt", "txt", "xlsx", "ods", "csv", "pptx", "odp"})},
             {"description", "Word: pdf, docx, odt, txt. Excel: pdf, xlsx, ods, csv. PowerPoint: pdf, pptx, odp."}}},
           {"sheet", {{"type", "string"}, {"description", "Optional worksheet name when exporting CSV."}}}}},
         {"required", nlohmann::json::array({"input", "format"})}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.preset != "minimal" && act.loaded_skills.contains("office");
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string in = args.value("input", std::string{});
    const std::string fmt = args.value("format", std::string{});
    return {"generic",
            is_recalc_ ? "重算表格公式" : "转换文档格式",
            in + (fmt.empty() ? "" : (" -> " + fmt)),
            in};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto world = ctx.world ? ctx.world : default_world_;
    if (!world) return {"TOOL_CONTEXT_UNAVAILABLE: Workspace world unavailable", true};

    const std::string input = args.value("input", std::string{});
    const std::string format = lowerAscii(args.value("format", std::string{}));
    const std::string sheet_arg = is_recalc_ ? std::string{} : args.value("sheet", std::string{});
    const std::string ext = extractLowerExtension(input);
    const OfficeFamily fam = classifyOfficeExtension(ext);

    if (is_recalc_) {
      if (fam != OfficeFamily::Excel || (format != "xlsx" && format != "xls" && format != "ods")) {
        return {"OFFICE_INVALID_FORMAT: document_recalculate requires xls/xlsx/ods input and format", true};
      }
    } else {
      if (fam == OfficeFamily::Unknown || fam == OfficeFamily::Pdf || !isValidConvertFormat(fam, format)) {
        return {"OFFICE_INVALID_FORMAT: Incompatible input '" + ext + "' and output format '" + format + "'", true};
      }
      if (!sheet_arg.empty() && format != "csv") {
        return {"OFFICE_INVALID_ARGS: 'sheet' is only supported when converting spreadsheets to CSV", true};
      }
    }

    auto resolved = world->resolveWorldPath(input, false);
    if (!resolved) return {resolved.error().code + ": " + resolved.error().message, true};
    auto src_bytes = world->readBinaryFile(input, kMaxOfficeInputBytes);
    if (!src_bytes) return {src_bytes.error().code + ": " + src_bytes.error().message, true};

    const std::filesystem::path home = ctx.dsh_home.empty() ? compat::resolveDshHome() : ctx.dsh_home;
    ScratchDirGuard scratch(home / "office-kit" / "tmp");
    const std::filesystem::path src_local = scratch.dir / utf::utf8ToWide("source." + ext);
    {
      std::ofstream ofs(compat::toNativeLongPath(src_local), std::ios::binary | std::ios::trunc);
      if (!ofs) return {"IO_WRITE_ERROR: Failed staging office input file", true};
      ofs.write(src_bytes->data(), static_cast<std::streamsize>(src_bytes->size()));
    }

    const std::vector<std::string> missing_fonts = detail::detectMissingFontsInOoxml(src_local, ext);
    std::filesystem::path converted_path;
    if (!is_recalc_ && format == "csv" && ext == "xlsx") {
      // 原生直读目标工作表导出 CSV，精确支持 sheet 参数且零 LibreOffice 依赖
      auto wb = compat::loadXlsxFile(src_local);
      if (!wb) return {wb.error().code + ": " + wb.error().message, true};
      auto sh = detail::findXlsxSheet(*wb, sheet_arg);
      if (!sh) return {sh.error().code + ": " + sh.error().message, true};
      converted_path = scratch.dir / L"source.csv";
      auto exp = detail::exportXlsxSheetToCsv(**sh, std::nullopt, converted_path);
      if (!exp) return {exp.error().code + ": " + exp.error().message, true};
    } else {
      auto converted = runSofficeConvert(scratch.dir, src_local, format, ctx.stop);
      if (!converted) return {converted.error().code + ": " + converted.error().message, true};
      converted_path = std::move(*converted);
    }

    const std::string out_name = extractFileStem(input) + "." + format;
    auto saved = commitToOfficeOutputStore(home, ctx.session_id, out_name, converted_path);
    if (!saved) return {saved.error().code + ": " + saved.error().message, true};

    // 将私有转换产物目录注册进当前会话 LocalWorld 可读范围（与只读访问协同）
    const std::string out_file_u8 = utf::wideToUtf8(saved->first.wstring());
    nlohmann::json val = {
        {"operation", is_recalc_ ? "recalculate" : "convert"},
        {"path", *resolved},
        {"file", out_file_u8},
        {"format", format},
        {"bytes", static_cast<int64_t>(saved->second)},
        {"missingFonts", missing_fonts},
    };
    if (!sheet_arg.empty()) val["sheet"] = sheet_arg;

    agent::ToolResult tr;
    tr.output = std::string(is_recalc_ ? "Recalculated " : "Converted ") + *resolved +
                " -> " + out_file_u8 + " (" + std::to_string(saved->second) + " bytes)";
    if (ctx.for_program) tr.program_value = val;
    tr.meta = std::move(val);
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> default_world_;
  bool is_recalc_ = false;
};

}  // namespace

void purgeOfficeOutputsForSession(const std::filesystem::path& dsh_home,
                                  std::string_view session_id) {
  if (session_id.empty()) return;
  std::scoped_lock lk(officeOutputStoreMutex());
  const std::string owner_seg = compat::encodeSegment(session_id);
  const std::filesystem::path owner_dir =
      dsh_home / "office-kit" / "outputs" / utf::utf8ToWide(owner_seg);
  std::error_code ec;
  std::filesystem::remove_all(compat::toNativeLongPath(owner_dir), ec);
}

namespace detail {

void registerOfficeTools(agent::ToolRegistry& registry,
                         std::shared_ptr<agent::IExecutionWorld> default_world) {
  registry.registerTool(std::make_shared<OfficeRenderTool>(default_world));
  registry.registerTool(std::make_shared<OfficeFileProducerTool>(default_world, false));
  registry.registerTool(std::make_shared<OfficeFileProducerTool>(std::move(default_world), true));
}

}  // namespace detail

}  // namespace dsh::exec
