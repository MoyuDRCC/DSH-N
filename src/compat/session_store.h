#pragma once

#include "base/result.h"
#include "base/event_bus.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "compat/session_types.h"
#include "compat/zstd_frames.h"

#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

struct SessionStoreSharedState;
struct SessionWriteClaim;

// 单轮在磁盘日志中的事件与帧边界元数据（用于自适应尾窗预算与 O(页) 精准按轮解码）
struct LogTurnIndexEntry {
  int turn = 0;
  uint64_t start_seq = 0;
  uint64_t end_seq = 0;
  uint32_t start_frame = 0;
  uint32_t end_frame = 0;
  uint32_t event_count = 0;
  uint32_t raw_bytes = 0;
};

// 轻量级磁盘会话帧与轮次索引（不含明文与 JSON DOM，万帧级会话仅占约 300KB）
struct SessionLogIndex {
  std::filesystem::path log_path;
  uint64_t file_size = 0;
  int64_t mtime_ns = 0;
  bool is_zstd = true;
  int source_version = kSessionFormatVersion;
  SessionHeader header;
  uint64_t event_count = 0;
  uint64_t committed_event_count = 0;
  uint64_t inherited_event_count = 0;
  std::optional<uint64_t> latest_inherited_seed_seq;  // 全日志最后一条 inherited:true 的 session/end-seed 位点
  size_t committed_bytes = 0;
  bool had_torn_tail = false;
  std::vector<ZstdFrameSpan> frames;
  std::vector<uint64_t> frame_first_seq;  // 与 frames 等长，记录每帧首条事件的全局 seq（兼容旧版无 seq 字段日志）
  std::vector<LogTurnIndexEntry> turns;
};

struct LoadedSession {
  SessionHeader header;
  std::vector<SessionEvent> events;
  uint64_t inherited_event_count = 0;
  uint64_t committed_event_count = 0;
  std::filesystem::path log_path;
  int source_version = kSessionFormatVersion;
  bool had_torn_tail = false;
  size_t committed_bytes = 0;
};

struct SessionListPreview {
  std::string title;
  bool has_turn_start = false;
  int64_t last_prompt_at_ms = 0;
};

struct ScanSessionMeta {
  SessionHeader header;
  uint64_t event_count = 0;
  uint64_t committed_event_count = 0;
  uint64_t inherited_event_count = 0;
  int source_version = kSessionFormatVersion;
  bool had_torn_tail = false;
  size_t committed_bytes = 0;
};

// 持久化快照：header 之外的 revision 为跨实例/重启可比较的 opaque 变更令牌，不落盘。
struct SessionPersistenceSnapshot {
  SessionHeader header;
  std::string revision;
  uint64_t size_bytes = 0;
  std::filesystem::path log_path;
};

// Fork 子会话的父源：继承父已存日志前 end_seq 条，并追加子自有 continuation（seq 从 end_seq 连续）。
struct SessionForkParentSource {
  std::string session_id;
  uint64_t end_seq = 0;
  std::vector<SessionEvent> continuation;
};

struct SessionCreateOptions {
  std::optional<uint64_t> inherited_event_count;
  std::optional<SessionForkParentSource> parent_source;
};

// 永久删除预留：持有进程内写占用与跨进程写租约；deleteHistory 原子改名移走历史，析构自动释放。
class SessionDeletionReservation {
public:
  SessionDeletionReservation() = default;
  ~SessionDeletionReservation();
  SessionDeletionReservation(const SessionDeletionReservation&) = delete;
  SessionDeletionReservation& operator=(const SessionDeletionReservation&) = delete;
  SessionDeletionReservation(SessionDeletionReservation&& other) noexcept;
  SessionDeletionReservation& operator=(SessionDeletionReservation&& other) noexcept;

  // 移走已预留会话的历史；成功后该会话对 stat/list/open 均不可见，重复调用返回错误。
  Result<void> deleteHistory();
  void release() noexcept;
  bool valid() const noexcept;

private:
  friend class SessionStore;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 已持有 Protocol B 写租约的活跃会话写句柄
class SessionWriteHandle {
public:
  SessionWriteHandle() = default;
  ~SessionWriteHandle();
  SessionWriteHandle(const SessionWriteHandle&) = delete;
  SessionWriteHandle& operator=(const SessionWriteHandle&) = delete;
  SessionWriteHandle(SessionWriteHandle&& other) noexcept;
  SessionWriteHandle& operator=(SessionWriteHandle&& other) noexcept;

  const SessionHeader& header() const noexcept { return header_; }
  const std::filesystem::path& logPath() const noexcept { return log_path_; }
  SessionSeq nextSeq() const noexcept { return next_seq_; }
  bool valid() const noexcept { return lease_.held() && claim_ != nullptr; }

  // 校验 seq 连续性并以多帧带校验和 Zstd 原子追加到日志
  Result<void> appendEvents(const std::vector<SessionEvent>& events);
  // 将大批量种子事件在内存中按轮次/字节预算压缩为多个独立 Zstd 帧后单次持久化刷盘，兼顾 O(页) 随机读与写盘吞吐
  Result<void> appendEventsChunked(std::span<const SessionEvent> events);

  void close() noexcept;

private:
  friend class SessionStore;
  SessionHeader header_;
  std::filesystem::path log_path_;
  LogCompression compression_ = LogCompression::Zstd;
  SessionWriteLease lease_;
  SessionSeq next_seq_ = 0;
  std::shared_ptr<SessionStoreSharedState> shared_;
  std::shared_ptr<SessionWriteClaim> claim_;
};

// $DSH_HOME/sessions 读写存储引擎（完全兼容 dsh session-persistence-jsonl）
class SessionStore {
public:
  explicit SessionStore(std::filesystem::path sessions_root,
                        LogCompression default_compression = LogCompression::Zstd);
  ~SessionStore();
  SessionStore(const SessionStore&) = delete;
  SessionStore& operator=(const SessionStore&) = delete;

  const std::filesystem::path& root() const noexcept { return root_; }

  // 逻辑存储跨实例/重启的稳定身份：JSON 数组串 ["jsonl", 绝对根路径]，仅运行时使用。
  std::string persistenceId() const;
  // 订阅合并后的持久化变更通知；返回的订阅析构时自动退订。
  dsh::Subscription subscribeFlushed(std::function<void(const std::vector<std::string>&)> listener);
  // 立即派发合并窗口中挂起的持久化变更通知。
  void drainFlushed();
  // 点查/列举带 opaque revision 的持久化快照，供派生缓存比较，不打开或拥有会话。
  Result<std::optional<SessionPersistenceSnapshot>> statSession(std::string_view session_id) const;
  Result<std::vector<SessionPersistenceSnapshot>> listSessionSnapshots() const;

  // 永久删除：预留会话的进程内占用与写租约，成功后可 deleteHistory 移走历史。
  Result<SessionDeletionReservation> reserveDeletion(std::string_view session_id);

  // 仅读取首帧 Header 快速列举所有会话（零全文件解压）
  Result<std::vector<SessionSummary>> listSessions() const;

  // 列举 sessions 根下全部项目目录，供调用方按目录分片并行扫描
  std::vector<std::filesystem::path> listProjectDirs() const;

  // 扫描单个项目目录下的所有会话首帧 Header（复用目录枚举缓存的 file_size 与 mtime）
  std::vector<SessionSummary> listSessionsInProjectDir(const std::filesystem::path& project_dir) const;

  // 按 session_id 经安全段编码直接定位单会话目录并读取最新代首帧 Header（零全盘扫描）
  std::optional<SessionSummary> findSessionById(std::string_view session_id) const;

  // 解析会话目录并读取首帧元数据
  Result<SessionSummary> readHeader(const std::filesystem::path& log_path) const;

  // 仅读取头部 64KB Zstd 前缀快速提取会话标题、是否已开始首轮与最后人工提问时间
  SessionListPreview readListPreview(const std::filesystem::path& log_path, size_t max_bytes = 72) const;

  // 仅读取头部 64KB Zstd 前缀快速提取会话标题（避免启动阶段对数十 MB 历史会话全量解压）
  std::string readTitlePreview(const std::filesystem::path& log_path, size_t max_bytes = 72) const;

  // 零全量驻留流式扫描会话事件（单帧解压 + 逐条回调即销毁，峰值内存与事件总数解耦）；
  // 若 on_event 返回 false 则提前终止扫描。
  Result<ScanSessionMeta> scanSession(
      const std::filesystem::path& log_path,
      const std::function<bool(SessionEvent&&)>& on_event) const;

  // 单遍流式扫描并同步产出 SessionLogIndex；每条事件以零分配信封视图 + 原始行切片回调，
  // 供调用方跳过非尾窗重型事件 JSON 解析，仅对必要元数据与尾部窗口按需物化；支持 max_bytes 截止边界。
  Result<std::shared_ptr<SessionLogIndex>> scanSessionIndexed(
      const std::filesystem::path& log_path,
      const std::function<bool(const SessionEventEnvelope& env,
                               std::string_view raw_line,
                               uint32_t frame_index,
                               int source_version)>& on_line,
      uint64_t max_bytes = UINT64_MAX) const;

  // 依据 SessionLogIndex 仅 seek 读取并解码 [from_turn .. to_turn] 区间对应的帧（O(页) I/O 与解析）
  Result<void> readSessionTurnRange(
      const SessionLogIndex& index,
      int from_turn,
      int to_turn,
      const std::function<bool(SessionEvent&&)>& on_event) const;

  // 冷读完整会话（无需写锁；自动支持 v0-v4 解码与尾帧截断恢复；内置轻量会话 2 槽位 ColdLogMemo）。
  // v0–v3 旧格式在这里只做宽容只读解码（不迁移、不写盘），返回旧事件原貌；语义迁移只发生在 openForWrite。
  Result<LoadedSession> readSession(const std::filesystem::path& log_path) const;
  Result<LoadedSession> readSessionById(const std::optional<std::string>& cwd,
                                        std::string_view session_id) const;

  // 创建全新 v4 会话并获取 Protocol B 写租约（首帧强制单行 SessionHeader）
  Result<SessionWriteHandle> createSession(const SessionHeader& header,
                                           const std::vector<SessionEvent>& initial_events = {},
                                           const SessionCreateOptions& options = {});

  // 打开已有会话以续写：获取 Protocol B 写租约，自动修复截断尾帧，若源为 v0-v3 则走完整相邻迁移链并原子发布 v4。
  // 迁移成功后写 <v4 日志名>.migrated.json 一次性标记（{v4File,v4Sha256,sourceVersion}）；之后无论用 v4 还是旧 generation
  // 路径打开，都先看标记并转去验证/打开现有 v4（不重迁；返回的 handle.logPath() 给出当前 v4 路径）。无有效标记时绝不
  // 覆盖已有 v4：字节与迁移产物一致才沿用；不一致或 v4 残留未迁移旧语义 → 返回 SESSION_MIGRATION_CONFLICT。
  // 可选传入 on_event 在校验扫描同遍流式消费事件，避免挂载大历史会话时二次全量解压。
  Result<SessionWriteHandle> openForWrite(
      const std::filesystem::path& log_path,
      const std::function<bool(SessionEvent&&)>& on_event = nullptr,
      uint64_t* out_inherited_event_count = nullptr);

  // 构造 Fork 种子事件列表（精确截断至 inherited_count 并追加 session/end-seed { inherited: true }）
  static std::vector<SessionEvent> buildForkSeed(const std::vector<SessionEvent>& source_events,
                                                 uint64_t inherited_count,
                                                 int64_t now_ms);

  // 仅内存运行期压缩/还原大块 tool/result 的 message.content（>=8 KiB 且 Zstd 1 级压缩收益 >=30%）
  static bool packToolResultContent(SessionEvent& ev);
  static nlohmann::json unpackToolResultContent(const SessionEvent& ev);
  // 仅在解压与 JSON 解析均成功并写回后清除压缩副本并返回 true；失败时保留原压缩载荷并返回 false
  static bool restoreToolResultContentInPlace(SessionEvent& ev);

  // 零分配顶层信封与轻量字段提取（用于跳过历史大载荷 JSON DOM 解析）
  static bool scanEventEnvelope(std::string_view line, SessionEventEnvelope& out) noexcept;
  static void extractAssistantLightSummary(std::string_view data_raw, AssistantLightSummary& out);
  static std::string_view peekJsonStringField(std::string_view obj_raw,
                                              std::string_view key1,
                                              std::string_view key2 = {}) noexcept;
  static size_t peekRequestHeaderToolsBytes(std::string_view data_raw) noexcept;

  // 单行 Header / Event 序列化（公开供测试与诊断调用）
  static Result<SessionHeader> parseHeaderLine(std::string_view line);
  static nlohmann::json serializeHeader(const SessionHeader& header);
  static Result<SessionEvent> parseEventLine(std::string_view line, int source_version);
  static nlohmann::json serializeEvent(const SessionEvent& ev);

private:
  friend class SessionWriteHandle;
  friend class SessionDeletionReservation;
  struct MemoEntry {
    std::filesystem::path path;
    uint64_t file_size = 0;
    int64_t mtime_ns = 0;
    LoadedSession loaded;
  };

  std::filesystem::path root_;
  LogCompression compression_;
  std::shared_ptr<SessionStoreSharedState> shared_;
  mutable std::mutex memo_mu_;
  mutable std::deque<MemoEntry> cold_memo_;  // 最多保留 2 槽位（COLD_LOG_MEMO_MAX_ENTRIES）
};

}  // namespace dsh::compat
