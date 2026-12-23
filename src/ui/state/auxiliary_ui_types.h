#pragma once

#include "compat/config_store.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dsh::ui {

// 辅助模型设置页的只读 Host 快照（模型目录 + 共享行/任务行的生效值与 revision）。
struct AuxiliaryUiEffort {
  std::string id;
  std::string name;
};

struct AuxiliaryUiModel {
  std::string id;
  std::string name;
  std::vector<AuxiliaryUiEffort> efforts;
};

struct AuxiliaryUiProviderGroup {
  std::string id;
  std::string name;
  std::vector<AuxiliaryUiModel> models;
};

struct AuxiliaryUiTask {
  std::string id;
  std::string ns;
  std::string label_en;
  std::string label_zh;
  std::string notice;
  std::string owner_plugin;
  bool default_auxiliary = true;
  bool default_lowest = false;
  std::string revision;
  compat::AuxiliaryModelChoice model;
  std::optional<std::string> reasoning_effort;
};

struct AuxiliaryUiRoute {
  std::string provider;
  std::string model;
};

struct AuxiliaryUiSnapshot {
  uint64_t version = 0;
  bool available = false;   // 无 auxiliary 服务时整个区块不渲染
  bool writable = true;
  std::string error;        // 设置读取失败；非空时不展示遗留控件
  std::string catalog_error;
  compat::AuxiliaryModelSharedConfig shared;
  std::string shared_revision;
  compat::AuxiliaryModelChoice shared_model;
  std::optional<std::string> shared_reasoning_effort;
  AuxiliaryUiRoute primary_default;  // catalog.default：主模型预览使用部署默认
  enum class AutomaticKind : uint8_t { Route, Primary, Blocked };
  AutomaticKind automatic_kind = AutomaticKind::Primary;
  std::string automatic_provider;
  std::string automatic_model;
  std::vector<AuxiliaryUiProviderGroup> groups;
  std::vector<AuxiliaryUiTask> tasks;
};

enum class AuxiliaryWriteKind : uint8_t { Written, Refused, Conflict, Unconfirmed };

struct AuxiliaryWriteOutcome {
  AuxiliaryWriteKind kind = AuxiliaryWriteKind::Unconfirmed;
  std::string message;
};

}  // namespace dsh::ui
