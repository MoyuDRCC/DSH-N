#pragma once

#include "ui/state/dock_workbench_state.h"

#include <optional>

namespace dsh::ui {

// 解析后的 Markdown 文件链接目标（路径 + 可选 1-based 目标行号）
struct ParsedFileLink {
  std::wstring path;
  size_t line = 0;
};

// 解析会话或文档中的 Markdown 文件链接（支持 file://、相对/绝对路径、%XX 解码、#L 行号与 :行号 后缀）
std::optional<ParsedFileLink> parseMarkdownFileLink(std::wstring_view raw_url, bool remote_posix = false);

// 路径匹配与链接编码公共辅助
std::wstring normalizeFileLookupKey(std::wstring_view raw);
std::wstring extractFileLeafName(std::wstring_view path);
bool hasFileExtension(std::wstring_view leaf) noexcept;
std::wstring encodeFileLinkUrl(std::wstring_view path, size_t line = 0);

// 右侧工作台本地与远程 SFTP 文件读写、多格式预览判定与目录树异步扫描辅助函数
FilePreviewKind detectFilePreviewKind(std::wstring_view path);
std::wstring buildFileUrl(std::wstring_view abs_path);
// 文件预览资源键：本地文件为规范本地路径；远端文件为 ssh://<hostId><远端规范路径>，含主机分区。
std::wstring makeFileResourceKey(const std::string& host_id, std::wstring_view path);
// 从远端资源键解析 hostId 与远端绝对路径；非远端资源键返回 false。
bool parseRemoteFileResourceKey(std::wstring_view key, std::string& host_id, std::wstring& path);
bool isBinaryPreviewKind(FilePreviewKind kind) noexcept;
FileLoadFailureKind classifyFileLoadFailure(const Error& err) noexcept;
uint64_t parseFileTooLargeLimitBytes(const Error& err) noexcept;
OpenFileTab makeFailedFileTab(const std::wstring& path,
                              FileLoadFailureKind failure,
                              std::wstring message = {},
                              bool read_only = false,
                              uint64_t limit_bytes = 0);
OpenFileTab makeLoadingFileTab(const std::wstring& path, bool read_only = false, bool is_remote = false);

Result<OpenFileTab> loadNewWorkspaceFileTab(agent::IExecutionWorld& world,
                                            const std::filesystem::path& cache_root,
                                            std::wstring_view raw_utf16_req,
                                            const std::wstring& resolved_key);

// 只读加载本地工作区外绝对路径文件（供右侧面板预览，不放宽 Agent 沙箱边界）
Result<OpenFileTab> loadLocalReadOnlyFileTab(const std::filesystem::path& abs_path,
                                             const std::filesystem::path& cache_root = {});

Result<void> reloadOpenFileTab(agent::IExecutionWorld& world,
                               const std::filesystem::path& cache_root,
                               OpenFileTab& tab);

Result<void> loadOrRefreshConfigFileTab(const std::filesystem::path& dsh_home,
                                        compat::ConfigStore& cfg_store,
                                        const compat::NativeUiConfig& current_cfg,
                                        std::unordered_map<std::wstring, OpenFileTab>& open_files,
                                        std::wstring& out_key,
                                        std::wstring& out_title);

Result<void> saveOpenFileTab(agent::IExecutionWorld& world, OpenFileTab& tab);

void scanWorkspaceFilesAsync(
    ThreadPool& pool,
    std::shared_ptr<agent::IExecutionWorld> world,
    std::stop_token stop,
    DockWorkbenchState::PostUiFn post_ui,
    std::function<void(std::vector<std::string>, std::vector<std::wstring>)> on_ui_done);

}  // namespace dsh::ui
