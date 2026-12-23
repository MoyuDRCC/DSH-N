#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::exec { class LocalWorld; }

namespace dsh::plugin::worktree_detail {

#if defined(_WIN32)
inline constexpr const char* kGitSafePrefix = "git -c core.hooksPath=NUL -c core.fsmonitor=false ";
#else
inline constexpr const char* kGitSafePrefix = "git -c core.hooksPath=/dev/null -c core.fsmonitor=false ";
#endif

std::string shellSingleQuoteLocal(std::string_view s);
std::string trimLine(std::string s);
bool isWithinPath(std::string_view root, std::string_view candidate);
Result<std::string> validateWorktreeBranch(std::string_view raw);
Result<std::string> validateGitRef(std::string_view raw);
void ensureWorktreesExcluded(exec::LocalWorld& probe_world,
                              const std::filesystem::path& repo_path,
                              const std::string& repo_root_utf8,
                              std::stop_token stop = {});
nlohmann::json makeCreatedPayload(const std::string& wt_path,
                                  const std::string& branch,
                                  const std::string& base_commit,
                                  const std::string& repo_root);
bool isPathStrictlyInsidePool(const std::filesystem::path& wt_path,
                              const std::filesystem::path& repo_path);

}  // namespace dsh::plugin::worktree_detail
