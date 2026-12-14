#pragma once

#include <filesystem>
#include <string_view>

namespace dsh::exec {

// 会话销毁时立即回收 $DSH_HOME/office-kit/outputs/<session_id> 私有转换产物目录
void purgeOfficeOutputsForSession(const std::filesystem::path& dsh_home,
                                  std::string_view session_id);

}  // namespace dsh::exec
