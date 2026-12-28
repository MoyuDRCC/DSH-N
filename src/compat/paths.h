#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::compat {

enum class LogCompression : uint8_t {
  Zstd,
  None,
};

// 解析 $DSH_HOME：显式覆盖 > 环境变量 DSH_HOME > ~/.dsh
std::filesystem::path resolveDshHome(const std::optional<std::filesystem::path>& override_home = std::nullopt);

// 首启默认工作区目录：<Documents>/deepseek-harness/default-workspace；平台 Documents 不可用时返回 nullopt
std::optional<std::filesystem::path> defaultWorkspaceDirectory();

// DSH-N 专属配置与持久化根目录（$DSH_HOME/dsh-native），与 DSH 共享文件彻底隔离
std::filesystem::path nativeDataDir(const std::filesystem::path& dsh_home);

// Windows 超长路径兼容转换：当绝对路径接近/超过 MAX_PATH (260) 时自动添加 \\?\ 前缀（无需系统注册表开启 LongPathsEnabled），
// 同时提供剥离前缀辅助用于 UI 展示和跨组件传递。
std::filesystem::path toNativeLongPath(const std::filesystem::path& p);
std::filesystem::path stripNativeLongPathPrefix(const std::filesystem::path& p);

// UTF-16 码元安全段编码（防止路径穿越与碰撞）
std::string encodeSegment(std::string_view raw);

// 项目目录键（连续 /\: 折叠为 -，~XXXX UTF-16 转义，前导 - 剥离，251 截断，包裹 --...--）
std::string projectKey(std::string_view cwd);

// 会话目录与各代日志路径
std::filesystem::path projectDir(const std::filesystem::path& sessions_root, const std::optional<std::string>& cwd);
std::filesystem::path sessionDir(const std::filesystem::path& sessions_root,
                                 const std::optional<std::string>& cwd,
                                 std::string_view session_id);

std::string generationLogFilename(int version, LogCompression compression = LogCompression::Zstd);
std::optional<int> parseGenerationLogFilename(std::string_view filename, LogCompression& out_compression);

std::filesystem::path generationLogPath(const std::filesystem::path& sessions_root,
                                        const std::optional<std::string>& cwd,
                                        std::string_view session_id,
                                        int version,
                                        LogCompression compression = LogCompression::Zstd);

}  // namespace dsh::compat
