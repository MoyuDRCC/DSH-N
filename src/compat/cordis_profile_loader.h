#pragma once

#include "compat/config_store.h"

#include <filesystem>
#include <string>
#include <vector>

namespace dsh::compat {

// 按 provider_id 更新或追加提供商路由配置（合并同一 provider 的后续片段）
void upsertProviderProfile(std::vector<ModelRouteProfile>& list, ModelRouteProfile profile);

// 一层 cordis.patch.yml 的定位信息。required=false 时文件缺失按空层处理（profile / home 层）；
// required=true 时缺失或不可读返回错误（启动器显式传入的 --patch overlay）。
struct CordisPatchLayer {
  ConfigLayerKind kind = ConfigLayerKind::Profile;
  std::string label;
  std::filesystem::path path;
  bool required = false;
};

// 按 layers 给出顺序解析 rc.4 include 方言 patch 列表并映射到 NativeUiConfig：
// - 后层逐键覆盖前层，生效键来源写入 out_sources（可为空）；
// - 被消费字段中的 !!js 记录 UNSUPPORTED_JS_CONFIG 并停用受影响条目（不执行 JS）；
// - 未知段 / 未知嵌套块 / 不支持的行选项记录对应诊断，不静默丢弃；
// - 支持顶层 insert 与以 group 行为目标的行内 insert（向目标 config 追加子项）；所有 group:true 行的 config 数组
//   （insert 项及非 insert 覆盖，含嵌套 group）中省略 id 的子项分配确定性唯一 id（dsh-auto-N，避开全部层显式 id）；
//   insert 目标不存在/非 group 记诊断；
// - 平台专属行（pwsh-sandbox / bash-sandbox）在不匹配的平台上诊断跳过；disabled 按 rc.4 后写覆盖生效，
//   group 行自身始终启用，但其 disabled:true（或无法求值的 !!js）沿父链使非 group 子孙行的配置整体不生效。
Result<void> mergeCordisProfileLayers(const std::vector<CordisPatchLayer>& layers,
                                      NativeUiConfig& cfg,
                                      std::vector<ConfigSource>* out_sources,
                                      std::vector<ConfigDiagnostic>* out_diagnostics);

}  // namespace dsh::compat
