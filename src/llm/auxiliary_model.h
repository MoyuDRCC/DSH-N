#pragma once

#include "base/result.h"
#include "compat/config_store.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::llm {

class ProviderRegistry;

// 共享辅助模型服务的任务声明（对应上游 auxiliary-model-<id> 行与四类消费者）。
struct AuxiliaryTaskDescriptor {
  std::string id;             // "session-title" | "timeline-report" | "translation" | "auto-review"
  std::string settings_ns;    // "auxiliary-model-<id>"
  std::string label_en;
  std::string label_zh;
  bool default_auxiliary;     // true=auxiliary，false=primary
  bool default_lowest;        // true=lowest，false=inherit
  std::string notice;         // "" | "history" | "fullAccess" | "sessionLog"（供设置页提示）
  std::string owner_plugin;   // 声明该任务的插件 id（设置页据此在当前活跃插件的页面展示覆盖行）
};

// 四个内建任务按固定顺序声明；未知任务 id 由 resolve 返回错误。
const std::vector<AuxiliaryTaskDescriptor>& auxiliaryTaskDescriptors();
const AuxiliaryTaskDescriptor* findAuxiliaryTaskDescriptor(std::string_view id);

// 缺省 Automatic 候选顺序：账号 Flash -> 官方 Flash -> 主模型。
const std::vector<compat::AuxiliaryModelRoute>& defaultAuxiliaryCandidates();

// 已加载模型目录快照：provider -> 模型 id 列表；nullopt 表示该提供方目录查询失败，缺失键表示未查询。
using AuxiliaryCatalog = std::unordered_map<std::string, std::optional<std::vector<std::string>>>;

// previewAutomatic 的结果：首候选、回退 primary、或遇到失败目录（blocked，对应上游 null）。
struct AutomaticPreview {
  enum class Kind : uint8_t { Route, Primary, Blocked };
  Kind kind = Kind::Primary;
  std::string provider;
  std::string model;
};

// 一次辅助调用的选定路由与推理等级策略。
struct AuxiliarySelection {
  std::string provider;
  std::string model;
  // nullopt 表示不覆盖调用方默认等级；任务声明 lowest 时这里会给出目标模型支持的最低等级。
  std::optional<std::string> reasoning_effort;
};

// 纯函数选择器（不联网）：先按共享/任务配置确定路由，再用已加载模型定义校验 reasoning 等级。
// - explicit / lowest：模型不支持显式等级时返回 UNSUPPORTED_REASONING_EFFORT；
// - inherited（任务声明 inherit 且未覆盖）：共享等级不支持时通过 warn 提示并回退，不静默；
// - Automatic 依次检查 candidates 是否出现在 ProviderRegistry 的模型列表中，全部缺失则回退 primary。
Result<AuxiliarySelection> resolveAuxiliaryTask(
    const compat::AuxiliaryModelSharedConfig& shared,
    const compat::AuxiliaryModelTaskConfig* task_preference,
    const AuxiliaryTaskDescriptor& descriptor,
    const std::optional<compat::AuxiliaryModelRoute>& primary,
    const ProviderRegistry* providers,
    const std::function<void(const std::string&)>& warn = {});

// 仅使用调用方提供的目录快照计算 Automatic 的落点，不发起任何提供方请求。
AutomaticPreview previewAutomaticRoute(const compat::AuxiliaryModelSharedConfig& shared,
                                       const AuxiliaryCatalog& catalog);

// 进程内共享服务：由 PluginManager 放入 ServiceRegistry，四个消费方按任务 id 取用。
class AuxiliaryModelService {
public:
  AuxiliaryModelService(std::shared_ptr<compat::ConfigStore> config_store,
                        std::shared_ptr<ProviderRegistry> providers);

  // 当前声明的任务元数据（声明顺序），不查询提供方。
  const std::vector<AuxiliaryTaskDescriptor>& list() const;

  // 读取 ConfigStore 最新共享/任务配置并解析；primary 为 None 时仅 automatic 可用候选/固定路由可用。
  Result<AuxiliarySelection> resolve(std::string_view task_id,
                                     const std::optional<compat::AuxiliaryModelRoute>& primary = std::nullopt) const;

  // 用调用方传入的目录快照预览 Automatic；不联网。
  AutomaticPreview previewAutomatic(const AuxiliaryCatalog& catalog) const;

  // 仅从已加载的 ProviderRegistry 模型列表构建目录快照并预览；不联网。
  AutomaticPreview previewAutomaticFromLoadedModels() const;

private:
  std::shared_ptr<compat::ConfigStore> config_store_;
  std::shared_ptr<ProviderRegistry> providers_;
};

}  // namespace dsh::llm
