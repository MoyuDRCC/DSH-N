#pragma once

#include "plugin/plugin_context.h"

#include <filesystem>
#include <memory>

namespace dsh::plugin {

class IPlugin {
public:
  virtual ~IPlugin() = default;
  virtual Result<void> activate(PluginContext& ctx) = 0;
  virtual bool onConfigChanged(const nlohmann::json& new_config) {
    (void)new_config;
    return false;
  }
};

using PluginFactory = std::function<std::unique_ptr<IPlugin>()>;

struct DiscoveredBundle {
  PluginManifest manifest;
  std::filesystem::path bundle_dir;
  PluginFactory factory;
};

// 解析 $DSH_HOME/plugins/<dir>/plugin.json 外部扩展包（支持原生 C++ 运行时、UI 页面声明、技能、命令与预设）
Result<DiscoveredBundle> loadBundleFromDirectory(const std::filesystem::path& bundle_dir);

// 免解压预检 .dshn 安装包（解析清单、图标与当前平台二进制支持情况）
Result<PackagePreviewInfo> inspectDshnPackage(const std::filesystem::path& pkg_path);

// 校验插件目录清单合法性并打包为可分发 .dshn 安装包
Result<void> packBundleDirectoryToDshn(const std::filesystem::path& src_dir,
                                       const std::filesystem::path& out_dshn_path);

}  // namespace dsh::plugin
