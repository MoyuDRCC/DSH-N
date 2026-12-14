#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec {

// 支持 ** 跨级通配、* 单段通配、?、[abc] 字符类与 {a,b,c} 花括号展开的完整 Glob 匹配器
bool matchExtendedGlob(std::string_view pattern, std::string_view rel_path);

// 层级 .gitignore 规则评估器（支持目录限定、根锚定、** 通配与 ! 取反覆盖）
class GitIgnoreFilter {
public:
  explicit GitIgnoreFilter(const std::filesystem::path& workspace_root);

  // 按需加载目录自身 .gitignore
  void enterDirectory(const std::filesystem::path& dir_path, std::string_view dir_rel_slash);

  // 判断给定相对路径（统一 '/' 分隔符，不含前导 '/'）是否应被跳过
  bool isIgnored(std::string_view rel_path_slash, bool is_dir) const;

private:
  struct Rule {
    std::string base_prefix;  // 规则所在目录相对前缀（空表示工作区根）
    std::string pattern;
    bool negated = false;
    bool dir_only = false;
    bool anchored = false;
  };

  std::filesystem::path root_;
  std::vector<Rule> rules_;
};

}  // namespace dsh::exec
