#pragma once

#include "ui/model/chat_models.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::agent { struct SubagentLifecycleNotice; }

namespace dsh::ui {

// 子代理目录的 UI 加载态；只表达展示/重试，不复制运行时执行状态机。
enum class SubagentCatalogLoadState : uint8_t { Idle, Loading, Ready, Error, MigrationRequired };

// 一个父会话直接拥有的子代理目录条目。运行时生命周期事件提供 running 权威状态，
// 会话投影/目录事件提供身份、mode 与 timing；两者都合并到这一份事实中。
struct SubagentCatalogEntry {
  std::string id;
  std::string parent_session_id;
  std::wstring name;              // catalog v3 的代理名
  std::wstring label;             // catalog label / role_title
  std::string mode = "unknown";   // continuable / one-shot / unknown / external
  std::string provider;           // spawn / fork / 外部 provider id（仅作身份线索）
  std::string diagnostic;         // 目录损坏/不支持/不可用等条目级诊断
  std::wstring agent_type;
  std::wstring prompt_preview;
  std::wstring result_summary;
  std::string call_id;
  int turn = 0;
  int64_t created_at_ms = 0;
  int64_t duration_ms = 0;
  int64_t total_tokens = 0;
  int64_t active_since_ms = 0;
  int64_t ended_at_ms = 0;
  bool running = false;
  bool external = false;
  bool failed = false;
  bool last_turn_completed = false;
  bool runtime_known = false;      // 生命周期事件已给出终态，旧投影不得把它覆盖回去
  bool loaded = false;             // 所属父目录已有成功的投影/目录快照
  uint64_t generation = 0;
};

// UI 进程内共享的子代理目录只读事实源。按 parentSessionId 分组，所有写入都发生在 UI 线程。
// - 生命周期事件只写运行态与权威 running_children，不自行推导 label/mode；
// - projection/catalog 只补目录身份、mode 与 timing，不覆盖已由生命周期落定的运行态；
// - 切会话、父轮结束、归档或 offload 均不会清空其他父会话的目录或运行计数。
class SubagentCatalogStore {
 public:
  // 运行时事件（start/end）。seq 是注册表单调序号：同一父会话内丢弃迟到的旧 seq。
  bool noteLifecycle(const agent::SubagentLifecycleNotice& notice);

  // 完整投影快照替换一个父目录的直接子项（保留并发到达的生命周期运行项）。
  bool replaceProjection(std::string_view parent_session_id,
                         const std::vector<SubagentSpawnRecord>& rows);
  // 尾部投影增量或后台目录刷新：新 id 追加，已有 id 合并非空字段与 timing。
  bool mergeProjection(std::string_view parent_session_id,
                       const std::vector<SubagentSpawnRecord>& rows);
  // 后台完整后代目录按各自 parent_session_id 合并；不访问磁盘，只消费调用方传入的结果。
  bool applyDescendantSnapshot(std::string_view root_session_id,
                              const std::vector<SubagentSpawnRecord>& rows);

  // 加载状态与重试：再次 markLoading 即清 error 并进入 Loading。
  void markLoading(std::string_view parent_session_id);
  void setError(std::string_view parent_session_id, std::string error);
  void setMigrationRequired(std::string_view parent_session_id, std::string diagnostic = {});
  void noteDiagnostic(std::string_view parent_session_id,
                      std::string_view child_session_id,
                      std::string diagnostic);
  void clear();

  // 父会话视角读取。没有目录时 state=Idle、entries 为空；计数仍可来自生命周期权威值。
  SubagentCatalogLoadState state(std::string_view parent_session_id) const noexcept;
  bool loaded(std::string_view parent_session_id) const noexcept;
  const std::string& error(std::string_view parent_session_id) const noexcept;
  uint64_t generation(std::string_view parent_session_id) const noexcept;
  const std::vector<SubagentCatalogEntry>* entries(std::string_view parent_session_id) const noexcept;
  const SubagentCatalogEntry* findEntry(std::string_view parent_session_id,
                                        std::string_view child_session_id) const noexcept;
  const SubagentCatalogEntry* findEntryByChild(std::string_view child_session_id) const noexcept;

  // 侧栏/Dock 的同一个运行计数入口：直接子项、不含 external、不递归。
  int runningCount(std::string_view parent_session_id) const noexcept;
  // active lineage children / 团队胶囊使用的直接子项目录快照。
  std::vector<SubagentSpawnRecord> recordsFor(std::string_view parent_session_id) const;
  // R1–R8 面板使用的深度优先后代快照；external 不再展开，深度由父链现场计算。
  std::vector<SubagentSpawnRecord> descendants(std::string_view root_session_id) const;

 private:
  struct ParentCatalog {
    SubagentCatalogLoadState state = SubagentCatalogLoadState::Idle;
    bool loaded = false;
    std::string error;
    uint64_t generation = 0;
    uint64_t lifecycle_seq = 0;
    bool has_running_authority = false;
    int authoritative_running_children = 0;
    std::vector<SubagentCatalogEntry> entries;
  };

  static SubagentCatalogEntry entryFromRecord(const SubagentSpawnRecord& rec);
  static void mergeRecord(SubagentCatalogEntry& entry, const SubagentSpawnRecord& rec);
  static SubagentSpawnRecord recordFromEntry(const SubagentCatalogEntry& entry, int depth);
  static int derivedRunningCount(const ParentCatalog& catalog) noexcept;
  static void advanceGeneration(ParentCatalog& catalog);
  ParentCatalog& ensureCatalog(std::string_view parent_session_id);
  void collectDescendants(std::string_view parent_session_id, int depth,
                          std::vector<std::string>& seen,
                          std::vector<SubagentSpawnRecord>& out) const;

  std::unordered_map<std::string, ParentCatalog> catalogs_;
  // 上次 applyDescendantSnapshot(root) 出现过的父分组：下次快照缺席的要按空快照裁剪
  std::unordered_map<std::string, std::vector<std::string>> descendant_parents_;
};

}  // namespace dsh::ui
