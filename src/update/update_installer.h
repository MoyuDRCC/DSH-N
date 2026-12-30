#pragma once

#include "base/result.h"
#include "update/github_release_feed.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::update {

// 主进程完全关闭并释放单实例锁后，在 main() 尾声执行的更新移交描述
struct PendingUpdateHandoff {
  UpdateInstallMode mode = UpdateInstallMode::DevBuild;
  std::string version;
  std::filesystem::path installer_exe;  // NSIS 安装包，或便携版解压出的新版 dsh_desktop(.exe)
  std::filesystem::path target_dir;     // 当前应用所在安装目录
  std::filesystem::path error_file;     // 替换失败诊断文件（$DSH_HOME/updates/last_install_error.json）
  bool relaunch = true;
};

// 上一次便携版自替换或移交失败后回传的诊断记录
struct LastInstallError {
  std::string version;
  std::string code;
  std::string message;
  std::string path;
};

// 跨平台 UTF-8 路径互转（Windows 走 UTF-16，Linux 直接原生字节串避免 C locale 抛异常）
std::filesystem::path pathFromUtf8(std::string_view utf8);
std::string pathToUtf8(const std::filesystem::path& p);

// 获取当前可执行文件绝对路径
std::filesystem::path currentExecutablePath();

// 检测当前运行实例的安装形态（NSIS 安装版 / 便携 ZIP / Linux tar.gz / 开发构建）
UpdateInstallMode detectInstallMode(const std::filesystem::path& exe_path);

// 应用更新会整体替换的安装目录（Windows 安装版/便携包，或显式 DSH_DESKTOP_INSTALLATION_DIRECTORY；开发构建与其他平台默认空）
std::filesystem::path currentInstallationDirectory();

// 流式计算本地文件的 64 位小写 SHA-256（复用 dsh::crypto::Sha256）
Result<std::string> computeFileSha256(const std::filesystem::path& file_path);

// 校验已下载安装包文件的 SHA-256 是否与清单一致（恒定时间比对）
Result<void> verifyFileSha256(const std::filesystem::path& file_path, std::string_view expected_sha256);

// 解压便携包/Linux 压缩包至 staging/unpacked 并复核包内 SHA256SUMS.txt，返回新可执行文件路径
Result<std::filesystem::path> preparePortablePayload(const std::filesystem::path& archive_path,
                                                     const std::filesystem::path& unpacked_dir,
                                                     UpdateInstallMode mode);

// 拉起已准备好的更新移交进程（需在 main() 尾声完成 ctrl->shutdown() 与 SingleInstance::release() 后调用）
Result<void> launchUpdateHandoff(const PendingUpdateHandoff& handoff);

// 若命令行包含 --apply-portable-update，在单实例锁之前执行无头原子替换并返回一个退出码；否则返回 std::nullopt
std::optional<int> tryRunPortableSelfUpdateFromArgs(int argc, char** argv);

// 写入结构化安装/移交失败记录供下次启动时向用户弹出诊断
void writeInstallFailureRecord(const std::filesystem::path& error_file,
                               std::string_view version,
                               std::string_view code,
                               std::string_view message,
                               const std::filesystem::path& target_path);

// 清理 $DSH_HOME/updates/staging 下版本号 <= current_version 的历史暂存目录
void cleanupStaleStagingDirs(const std::filesystem::path& updates_root, std::string_view current_version);

// 清空 $DSH_HOME/updates/staging 全部暂存目录（用于切换更新渠道时丢弃旧目标）
Result<void> discardAllStagedUpdates(const std::filesystem::path& updates_root);

// 读取并消费上次安装/自替换失败写入的诊断信息
std::optional<LastInstallError> consumeLastInstallError(const std::filesystem::path& updates_root);

}  // namespace dsh::update
