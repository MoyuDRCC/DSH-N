#pragma once

#include "compat/session_types.h"
#include "el/ui.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/observability_services.h"
#include "ui/model/chat_models.h"
#include "ui/model/view_types.h"
#include "ui/surface/slot_broker.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/dsh_theme.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::plugin {
class CotTranslationService;
class DockBrowserBridgeService;
struct BrowserViewportSpec;
class ExternalPluginHostActions;
class UiContributionStore;
class UserTerminalInspectorService;
}  // namespace dsh::plugin

namespace dsh::ui {

class AppController;
struct ChatImportModalState;
class PluginModalHost;
class PluginUiGateway;

// 当前界面语言归一化码（zh/en/ja/es/fr/de/ru/pt），用于向插件网关与槽位网关传递完整语言集合。
std::string currentUiLanguageCode();

// 窄桥接接口：切断 UI 插件宿主对巨石 AppController 的反向编译耦合
class IUiHostBridge {
public:
  virtual ~IUiHostBridge() = default;

  virtual bool isDarkTheme() const noexcept = 0;
  virtual bool isEnglish() const noexcept = 0;
  virtual const std::string& activeSessionId() const noexcept = 0;
  virtual uint64_t chatViewGeneration() const noexcept = 0;
  virtual std::string activeWorkspaceUtf8() const = 0;
  virtual std::vector<compat::SessionEvent> activeSessionEvents() const = 0;
  virtual MainPage currentMainPage() const noexcept = 0;
  virtual std::string currentPluginPageId() const = 0;

  virtual void postUi(std::function<void()> fn) = 0;
  // 仅在 UI 线程执行回调，不触发整窗重建（供终端输出等高频局部重绘路径使用）
  virtual void postUiCallbackOnly(std::function<void()> fn) = 0;
  virtual void requestRecompose() = 0;
  virtual void navigateMainPage(MainPage page, std::string plugin_page_id = {}) = 0;
  virtual void openDockTab(std::wstring_view kind, std::wstring_view title = {}) = 0;
  virtual bool isDockTabVisible(std::wstring_view kind) const {
    (void)kind;
    return false;
  }
  virtual void toggleDockTab(std::wstring_view kind, std::wstring_view title = {}) {
    openDockTab(kind, title);
  }
  virtual bool isSessionRunning() const noexcept { return false; }
  virtual bool isSessionBlankState() const noexcept { return false; }
  virtual bool isSessionIdleForDraft() const noexcept { return isSessionBlankState() && !isSessionRunning(); }
  virtual float windowWidth() const noexcept { return 1440.f; }
  // 返回正文内容字号（默认 13px）
  virtual float contentFontSizePx() const noexcept { return 13.f; }
  virtual bool sendTimelineFollowUp(std::string message_utf8) {
    (void)message_utf8;
    return false;
  }
  virtual void openFileInDock(std::wstring_view path, size_t line = 0) = 0;
  virtual void appendComposerDraft(std::wstring_view text) = 0;
  virtual std::pair<std::wstring, int> snapshotComposerDraftAndCaret() const { return {{}, -1}; }
  virtual void insertVoiceTranscript(std::wstring_view text,
                                     const std::wstring& recorded_draft_snapshot,
                                     int recorded_caret_pos) {
    (void)recorded_draft_snapshot;
    (void)recorded_caret_pos;
    appendComposerDraft(text);
  }
  virtual void showBanner(std::wstring text) = 0;
  virtual void savePluginConfig(std::string_view plugin_id, nlohmann::json patch) = 0;
  virtual void pickAndImportDeepSeekChat() = 0;
  virtual bool hasCredentialRef(std::string_view ref) const = 0;
  virtual void onWorktreeRootChanged(const std::string& new_workspace_utf8) = 0;
  virtual plugin::PluginManager* hostPluginManager() noexcept { return nullptr; }
  virtual void openLink(std::wstring_view url) { (void)url; }
  virtual void onCuaStateChanged() {}
  virtual bool isModalObscuringWebView() const noexcept { return false; }
  virtual void openSessionById(std::string_view session_id) { (void)session_id; }
  virtual void showToast(std::wstring msg, bool warning = false) {
    (void)warning;
    showBanner(std::move(msg));
  }
  virtual void restartPlugin(std::string_view plugin_id) { (void)plugin_id; }
  virtual void loadActiveSessionEventsAsync(
      std::function<void(std::string session_id, uint64_t gen, std::vector<compat::SessionEvent> events)> on_loaded) {
    (void)on_loaded;
  }
};

struct PluginDockTabDescriptor {
  std::wstring kind;
  std::wstring title_zh;
  std::wstring title_en;
  std::wstring desc_zh;
  std::wstring desc_en;
  DshIcon icon = DshIcon::CubePlaceholder;
};

struct PluginNavDescriptor {
  std::string page_id;
  std::wstring title_zh;
  std::wstring title_en;
  DshIcon icon = DshIcon::Sparkle;
  std::string icon_svg;
  bool default_pinned = true;
};

// 桌面端 elcpp 插件扩展槽协调器：
// 统一管理导航/主页面、右侧 Dock、对话流富媒体卡片、思考块实时翻译、Composer 上下左右槽位、对话导入弹窗与自动 Schema 表单
class UiPluginHost {
public:
  UiPluginHost(std::shared_ptr<plugin::PluginManager> plugin_mgr, IUiHostBridge& bridge);
  ~UiPluginHost();

  // 将 @deepseek-ai/dsh-* 包名或别名归一化为内置插件 ID
  static std::string resolveOfficialPluginId(const plugin::PluginManager& mgr, std::string_view raw_name);

  // 绑定顶层控制器以导出用户侧栏终端只读检查服务
  void bindHostController(const std::shared_ptr<AppController>& ctrl);

  // 停机前期立即唤醒所有阻塞在 UI 桥接上的后台线程，防止 shutdown 死锁
  void beginShutdown();

  // 聊天区相关插件视觉态代际号（思考翻译回填、ActionCard 决策变更、插件启停时递增，供消息行 MemoScope 精确失效）
  uint64_t chatPluginUiGeneration() const noexcept {
    return chat_plugin_gen_ ? chat_plugin_gen_->load(std::memory_order_acquire) : 0;
  }

  // 为所有活跃后台插件服务绑定线程安全的 UI 重绘通知
  void bindServiceNotifications();

  // 宿主深浅主题或中英语言切换时同步通知统一 UI 网关与外部原生插件
  void notifyUiContextChanged();

  // 查询指定工具调用由拦截器附加的审批拦截原因
  std::wstring approvalReasonForCall(std::string_view call_id) const;

  // 1) 左侧导航与全屏主页面槽位
  std::vector<PluginNavDescriptor> activeNavPages() const;
  void renderPluginMainPage(std::string_view page_id, const DshPalette& pal, el::State<double> last_drag_click);
  // React Slot Surface 主页面（MainPage::PluginPage 的 __surface__ 页）
  void renderSurfacePage(const DshPalette& pal);
  // 原生设置页「插件设置」分区：独立 SlotSurface 视图，渲染 settings.section 的 React 条目
  // settings.section 的顶层条目（id + 本地化标题）：设置导航逐条对应一个槽位条目。
  struct SettingsNavEntry { std::string id; std::wstring title; };
  std::vector<SettingsNavEntry> settingsSectionEntries();
  // section_id 非空时只渲染该 settings.section 条目（view = settings.section#<id>）。
  void renderSettingsSurfaceSection(const DshPalette& pal, std::function<void()> onBack, std::string_view section_id = {});
  // React 座位视图：按槽位名懒建独立 SlotSurface（共享 SlotBroker），供主 UI 具体座位嵌入并渲染该槽位的 React 条目
  std::shared_ptr<SlotSurface> seatSurface(std::string_view slot_key);
  // 该槽位当前是否有可渲染的 React 条目（首次调用会确保 SlotBroker 已建立；按 revision 缓存）
  bool seatHasEntries(std::string_view slot_key);
  // workspace.dialogs.directoryFlow 的 owner 回调：由工作区编辑弹窗登记，$owner: intent 白名单校验后分发。
  struct DirectoryFlowCallbacks {
    std::function<void(const std::string&)> on_picked;
    std::function<void()> on_cancel;
    std::function<void(const std::string&)> on_error;
  };
  // 登记当前 owner 回调（每次弹窗 compose 更新，不推送槽位快照）。
  void setDirectoryFlowCallbacks(DirectoryFlowCallbacks callbacks);
  // 发布 directoryFlow 的 owner props {open,busy,onPicked,onCancel,onError}；仅变化时推送快照。
  void publishDirectoryFlowOwner(bool open, bool busy);
  // 渲染一组槽位（逗号分隔）的 React 座位：一个 WebView 渲染该组内所有有/无条目的槽位；全空则不占位。返回是否渲染。
  bool renderSeat(const DshPalette& pal, std::string_view slot_keys, float height, float width = 0.f);

  // 2) 右侧 Dock 标签页槽位
  std::vector<PluginDockTabDescriptor> activeDockTabs() const;
  bool renderDockTab(std::wstring_view tab_kind, const DshPalette& pal);

  // 3) 对话消息流结构化工具卡片槽位（读取 ChatDisplayItem::tool_meta）
  bool renderToolMetaCard(const ChatDisplayItem& item, const DshPalette& pal);

  // 4) 展开思考块的原位机器翻译与原文/译文切换槽位（返回 true 表示已接管思考正文渲染）
  bool renderReasoningBody(const ChatDisplayItem& item, const DshPalette& pal, float body_fs);
  void renderReasoningTranslationSlot(const ChatDisplayItem& item, const DshPalette& pal, float body_fs);

  // 5) Composer 顶部时间线任务条、Hero 新会话工作树开关与左右扩展槽位（工作树分支胶囊、原生麦克风语音输入）
  void renderHeroWorktreeSlot(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
  void renderComposerTopDockSlot(const DshPalette& pal, float card_w);
  void renderComposerLeftSlot(const DshPalette& pal);
  void renderComposerRightSlot(const DshPalette& pal);
  void renderMessageActionsSlot(std::wstring_view message_text, const DshPalette& pal);

  // 6) 侧边栏对话导入弹窗与外部插件通用原生弹窗 / 浮窗 / 槽位事件分发
  void openChatImportModal();
  void closeChatImportModal();
  bool isChatImportModalOpen() const noexcept;
  void renderChatImportModal(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
  bool hasActivePluginModal() const noexcept;
  bool closeTopmostPluginModal();
  void renderPluginModals(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
  std::shared_ptr<plugin::UiContributionStore> uiContributions() const;
  void dispatchSlotAction(std::string_view plugin_id,
                          std::string_view slot,
                          std::string_view action,
                          const nlohmann::json& payload = nlohmann::json::object());
  void openExternalOverlay(std::string_view plugin_id, std::string_view overlay_id);

  // 7) 通用 ConfigFieldSpec 声明式设置表单自动渲染器
  void renderSchemaConfigForm(const plugin::PluginRuntimeInfo& info, const DshPalette& pal);

  // 8) 获取内置浏览器桥接服务（供右侧栏控制条与折叠迷你状态胶囊读取/控制人机接管状态）
  std::shared_ptr<plugin::DockBrowserBridgeService> dockBrowserBridge() const noexcept {
    return dock_browser_bridge_;
  }

private:
  struct AliveGuard {
    std::mutex mu;
    std::atomic<bool> alive{true};
    IUiHostBridge* bridge = nullptr;
  };

  struct ExternalWebViewSlot {
    std::string plugin_id;
    std::shared_ptr<el::ui::WebViewController> ctrl;
  };

  bool ensureCotHydratedAsync(const std::string& sid, uint64_t gen);
  void ensureTimelineMinuteClock();
  void initExternalPluginSupport();
  void shutdownExternalPluginSupport();
  bool ensureSurfaceHost();
  // 处理 $owner: 前缀的 owner 回调 intent（白名单校验 + 来源条目校验）；返回是否已被 owner 通道接管。
  bool handleOwnerIntent(const nlohmann::json& intent);
  void refreshSurfaceSlots();
  void releaseExternalWebViewsForPlugin(std::string_view plugin_id);
  void appendExternalDockTabs(std::vector<PluginDockTabDescriptor>& out) const;
  bool renderExternalDockTab(std::wstring_view tab_kind, const DshPalette& pal);

  const std::thread::id ui_thread_id_ = std::this_thread::get_id();
  std::shared_ptr<plugin::PluginManager> mgr_;
  IUiHostBridge& bridge_;
  std::shared_ptr<AliveGuard> alive_guard_;
  Subscription will_disable_sub_;
  Subscription state_changed_sub_;
  Subscription contrib_changed_sub_;
  Subscription pre_exec_sub_;

  std::unique_ptr<PluginUiGateway> ui_gateway_;
  mutable std::mutex surface_mu_;
  std::mutex surface_refresh_mu_;
  std::shared_ptr<SlotBroker> surface_broker_;
  std::shared_ptr<SlotSurface> surface_;
  std::shared_ptr<SlotSurface> settings_surface_;
  std::unordered_map<std::string, std::shared_ptr<SlotSurface>> seat_surfaces_;
  std::function<void(const nlohmann::json&)> surface_intent_handler_;
  mutable std::mutex seat_cache_mu_;
  mutable uint64_t seat_cache_rev_ = UINT64_MAX;
  mutable std::unordered_set<std::string> seat_nonempty_;
  // 每个槽位当前可见条目数（与 seat_nonempty_ 同一次 revision 刷新）：renderSeat 按条目总数放大座位 WebView 高度。
  mutable std::unordered_map<std::string, uint32_t> seat_entry_counts_;
  // $owner: 回调与 directoryFlow owner props 发布状态（owner_mu_ 保护）
  mutable std::mutex owner_mu_;
  DirectoryFlowCallbacks directory_flow_callbacks_;
  std::string directory_flow_owner_signature_;
  bool directory_flow_owner_signature_valid_ = false;
  // Surface 条目增量对账：稳定键 (slot, pluginId, id) → SlotBroker registration / 内容签名
  std::unordered_map<std::string, uint64_t> surface_registrations_;
  std::unordered_map<std::string, std::string> surface_signatures_;
  bool surface_ready_ = false;
  std::unique_ptr<PluginModalHost> modal_host_;
  std::shared_ptr<plugin::ExternalPluginHostActions> external_host_actions_;
  mutable std::mutex external_wv_mu_;
  std::unordered_map<std::string, ExternalWebViewSlot> external_webviews_;

  mutable std::mutex approval_reasons_mu_;
  std::unordered_map<std::string, std::string> approval_reasons_;

  std::unordered_map<std::string, std::vector<el::ui::SelectOption>> select_options_cache_;

  // 会话诊断事件异步缓存：在后台线程池解析事件列表，避免 UI 帧同步读盘
  mutable std::mutex inspector_mu_;
  std::string inspector_req_sid_;
  uint64_t inspector_req_gen_ = UINT64_MAX;
  bool inspector_loading_ = false;
  std::shared_ptr<const std::vector<plugin::InspectorEventRow>> inspector_cache_rows_;

  // 按会话去重的思考翻译异步历史回放与时间线侧栏时钟代际
  const void* cot_svc_ = nullptr;
  std::string cot_requested_sid_;
  std::string cot_ready_sid_;
  std::shared_ptr<std::atomic<uint64_t>> timeline_clock_gen_;
  std::shared_ptr<std::atomic<uint64_t>> chat_plugin_gen_;

  std::shared_ptr<plugin::UserTerminalInspectorService> user_term_inspector_;
  std::shared_ptr<plugin::DockBrowserBridgeService> dock_browser_bridge_;
  std::shared_ptr<ChatImportModalState> import_modal_;
  std::weak_ptr<AppController> host_ctrl_;
};

std::shared_ptr<plugin::DockBrowserBridgeService> createDockBrowserBridge(
    std::shared_ptr<std::atomic<bool>> host_alive,
    std::thread::id ui_tid);
void bindDockBrowserBridgeController(const std::shared_ptr<plugin::DockBrowserBridgeService>& svc,
                                     const std::shared_ptr<AppController>& ctrl);
void shutdownDockBrowserBridge(const std::shared_ptr<plugin::DockBrowserBridgeService>& svc);
void ensureBrowserPersistentCallbacks(AppController& ctrl, struct BrowserTabState& b);
void applyBrowserViewportOnUi(AppController& ctrl,
                              struct BrowserTabState& b,
                              const plugin::BrowserViewportSpec& raw_spec,
                              bool reload_on_mobile_change,
                              std::function<void(bool will_reload)> on_cdp_done = {});

}  // namespace dsh::ui
