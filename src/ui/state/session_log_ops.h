#pragma once

#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/session_store.h"
#include "compat/storage_json.h"
#include "ui/model/view_types.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

std::string normalizeWorkspacePathKey(std::string p);
std::wstring formatWorkspaceDisplayLabel(std::string_view cwd_utf8);
std::wstring formatRelativeAgeText(int64_t modified_ms, bool english, int64_t now_ms = 0);
std::wstring formatAbsoluteDateTimeText(int64_t epoch_ms, bool english);
std::wstring formatAbbreviatedPathText(std::string_view path_utf8);

// 后台冷会话元数据补全条目（同步补全标题、空白态与最近用户提问时间）
struct ColdSessionMeta {
  std::string id;
  std::wstring title;
  bool blank = false;
  int64_t last_prompt_at_ms = 0;
};

// 后台渐进补全冷会话真实标题与空白/活跃时间戳状态
void hydrateColdTitlesAsync(
    ThreadPool& pool,
    std::shared_ptr<compat::SessionStore> session_store,
    std::shared_ptr<compat::WorkspaceStore> workspace_store,
    std::vector<std::pair<std::string, std::filesystem::path>> pending,
    std::stop_token stop,
    std::function<void(std::vector<ColdSessionMeta>)> on_batch);

// 后台批量全文检索历史会话正文（多词 AND 宽字符大小写无关匹配，按批回传、达到 max_matches 后提前停止并上报 has_more）
void searchSessionContentsAsync(
    ThreadPool& pool,
    std::shared_ptr<compat::SessionStore> session_store,
    std::wstring query_w,
    std::vector<std::pair<std::string, std::filesystem::path>> candidates,
    std::stop_token stop,
    std::function<void(std::vector<std::pair<std::string, std::wstring>>)> on_batch,
    std::function<void(bool has_more)> on_done = {},
    size_t max_matches = 50);

struct ForkSessionResult {
  SessionListRow row;
  std::vector<compat::SessionEvent> seed_events;
};

struct ReferencedSessionTarget {
  std::string session_id;
  std::string title_utf8;
  std::filesystem::path log_path;
};

// 解析用户消息中的 @session:<id> 引用，按预算抽取历史对话摘要并拼装 <referenced-sessions> 上下文块
std::string expandReferencedSessionsInPrompt(
    compat::SessionStore& session_store,
    const std::string& prompt_utf8,
    const std::vector<ReferencedSessionTarget>& targets,
    size_t max_bytes_per_session = 10240);

// 会话分叉切点策略（隔离按轮精确分支、整会话分支、侧边对话与重发最后一轮的语义）
enum class ForkCutMode : uint8_t {
  ExactSeq = 0,         // 精确截断到 target_seq（含边界）；不存在即报错
  LatestCompletedTurn,  // 截断到最后一个已完成轮次及紧随的独立尾部事件；无已完成轮次即报错
  HeadWithClosers,      // 复制当前日志末尾并在开放轮次处补收口事件（供侧边对话使用）
  BeforeLastTurn,       // 截断到最后一轮 turn/start 之前（供重发最后一轮使用）
};

// 按原版递增规则生成不冲突的分支标题：原标题 -> 原标题 (1) -> 原标题 (2)（兼容全角括号）
std::wstring formatNextForkTitle(std::wstring_view base_title,
                                 const std::unordered_set<std::wstring>& taken_titles);

// 磁盘分叉构建参数（cwd 严格以源日志 Header.cwd 为权威来源）
struct ForkSessionDiskRequest {
  std::string parent_id;
  std::filesystem::path src_log_path;
  std::wstring base_title;
  ForkCutMode cut_mode = ForkCutMode::LatestCompletedTurn;
  uint64_t target_seq = 0;
  std::unordered_set<std::wstring> taken_titles;
  bool english = false;
  std::string origin_override;
  // 若父会话当前存在活跃写者，写入刷盘同步后捕获的已落盘事件数上界，确保分叉前缀边界严格一致
  std::optional<compat::SessionSeq> max_persisted_count;
};

// 按指定切点策略读取源日志并构建新分支会话文件
Result<ForkSessionResult> createForkedSessionOnDisk(
    compat::SessionStore& session_store,
    const ForkSessionDiskRequest& req);

}  // namespace dsh::ui
