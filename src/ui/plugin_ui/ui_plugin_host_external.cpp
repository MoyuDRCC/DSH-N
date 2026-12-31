#include "ui/plugin_ui/ui_plugin_host.h"

#include "base/utf.h"
#include "compat/paths.h"
#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_modal_host.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64Ext(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::wstring_view trExt(bool /*en*/, std::wstring_view zh, std::wstring_view en_s) {
  return I18nCatalog::shared().translate(zh.data(), en_s.data());
}

// 桌面宿主反向能力桥：供外部插件通过 dsh/host/* JSON-RPC 调用原生窗口、弹窗、工作区与会话动作
class ExternalPluginHostActionsImpl final : public plugin::ExternalPluginHostActions {
public:
  ExternalPluginHostActionsImpl(std::shared_ptr<std::atomic<bool>> alive,
                                std::mutex* bridge_mu,
                                IUiHostBridge** bridge_slot,
                                std::weak_ptr<AppController>* host_ctrl_slot,
                                PluginModalHost* modal_host,
                                UiPluginHost* ui_host,
                                std::thread::id ui_tid)
      : alive_(std::move(alive)),
        bridge_mu_(bridge_mu),
        bridge_slot_(bridge_slot),
        host_ctrl_slot_(host_ctrl_slot),
        modal_host_(modal_host),
        ui_host_(ui_host),
        ui_thread_id_(ui_tid) {}

  Result<void> openSession(std::string_view session_id) override {
    if (session_id.empty()) return Error::make(ErrorDomain::Format, "EMPTY_SESSION_ID", "sessionId is empty");
    const std::string sid(session_id);
    if (!postToUi([sid](IUiHostBridge& b) { b.openSessionById(sid); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> openFile(std::string_view path_utf8, size_t line) override {
    if (path_utf8.empty()) return Error::make(ErrorDomain::Format, "EMPTY_PATH", "path is empty");
    const std::wstring wp = utf::utf8ToWide(path_utf8);
    if (!postToUi([wp, line](IUiHostBridge& b) { b.openFileInDock(wp, line); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<std::string> saveFileWithDialog(std::string_view default_name,
                                         std::string_view mime_type,
                                         std::string_view content) override {
    (void)mime_type;
    std::wstring chosen_path;
    const std::wstring def_w = utf::utf8ToWide(default_name.empty() ? "export.txt" : default_name);
    const bool ok_ui = runOnUiSync([&](IUiHostBridge& b) {
      el::ui::FileDialogOptions opt;
      opt.mode = el::ui::FileDialogMode::SaveFile;
      opt.multiple = false;
      opt.title = std::wstring(I18nCatalog::shared().translate(L"保存文件", L"Save File"));
      opt.defaultName = def_w;
      const std::string ws = b.activeWorkspaceUtf8();
      if (!ws.empty() && !ws.starts_with("ssh://")) opt.initialDir = utf::utf8ToWide(ws);
      const auto ext = std::filesystem::path(def_w).extension().wstring();
      if (ext.size() > 1 && ext.front() == L'.') {
        const std::wstring raw_ext = ext.substr(1);
        opt.filters = {{L"*." + raw_ext, raw_ext}, {L"*.*", L"*"}};
      }
      auto picked = el::ui::showFileDialog(opt);
      if (!picked.empty() && !picked.front().empty()) chosen_path = picked.front();
    });
    if (!ok_ui) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    if (chosen_path.empty()) return Error::make(ErrorDomain::Cancelled, "USER_CANCELLED", "Save dialog cancelled");

    std::filesystem::path dst(chosen_path);
    std::ofstream out(compat::toNativeLongPath(dst), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return Error::make(ErrorDomain::Io, "WRITE_FAILED",
                         "Cannot open file for writing: " + utf::wideToUtf8(chosen_path));
    }
    if (!content.empty()) out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out.good()) {
      return Error::make(ErrorDomain::Io, "WRITE_FAILED", "Failed to write file: " + utf::wideToUtf8(chosen_path));
    }
    return utf::wideToUtf8(chosen_path);
  }

  void showToast(std::string_view message_utf8,
                 std::string_view tone,
                 std::string_view action_label,
                 std::string_view action_plugin_id,
                 std::string_view action_id,
                 const nlohmann::json& action_payload) override {
    if (message_utf8.empty()) return;
    const std::wstring msg = utf::utf8ToWide(message_utf8);
    const std::string tone_s(tone);
    const std::wstring act_lbl = utf::utf8ToWide(action_label);
    const std::string act_pid(action_plugin_id);
    const std::string act_id(action_id);
    (void)postCtrl([msg, tone_s, act_lbl, act_pid, act_id, action_payload](AppController& c) {
      ToastTone t = ToastTone::Neutral;
      if (tone_s == "warning" || tone_s == "error") t = ToastTone::Warning;
      else if (tone_s == "success") t = ToastTone::Success;
      c.showPluginToast(msg, t, act_lbl, act_pid, act_id, action_payload);
    });
  }

  Result<nlohmann::json> showQuickPick(std::string_view owner_plugin_id,
                                       const nlohmann::json& spec,
                                       std::stop_token stop) override {
    if (!modal_host_) return Error::make(ErrorDomain::Internal, "NO_MODAL_HOST", "Modal host unavailable");
    return modal_host_->showQuickPick(owner_plugin_id, spec, stop);
  }

  Result<nlohmann::json> showFormModal(std::string_view owner_plugin_id,
                                       const nlohmann::json& spec,
                                       std::stop_token stop) override {
    if (!modal_host_) return Error::make(ErrorDomain::Internal, "NO_MODAL_HOST", "Modal host unavailable");
    return modal_host_->showFormModal(owner_plugin_id, spec, stop);
  }

  Result<nlohmann::json> showConfirm(std::string_view owner_plugin_id,
                                     const nlohmann::json& spec,
                                     std::stop_token stop) override {
    if (!modal_host_) return Error::make(ErrorDomain::Internal, "NO_MODAL_HOST", "Modal host unavailable");
    return modal_host_->showConfirm(owner_plugin_id, spec, stop);
  }

  Result<void> navigatePage(std::string_view page_id) override {
    const std::string pid(page_id);
    if (pid == "settings") {
      if (!postCtrl([](AppController& c) { c.openSettings(SettingsSection::General); })) {
        return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
      }
      return Result<void>::success();
    }
    if (!postToUi([pid](IUiHostBridge& b) {
          if (pid == "chat") b.navigateMainPage(MainPage::Chat, {});
          else if (pid == "plugins") b.navigateMainPage(MainPage::Plugins, {});
          else if (pid == "schedules") b.navigateMainPage(MainPage::Schedules, {});
          else b.navigateMainPage(MainPage::PluginPage, pid);
        })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> openDockTab(std::string_view kind, std::string_view title_utf8) override {
    const std::wstring wk = utf::utf8ToWide(kind);
    const std::wstring wt = utf::utf8ToWide(title_utf8);
    if (!postToUi([wk, wt](IUiHostBridge& b) { b.openDockTab(wk, wt); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> openOverlay(std::string_view plugin_id, std::string_view overlay_id) override {
    const std::string pid(plugin_id);
    const std::string oid(overlay_id);
    if (!ui_host_) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "UI host unavailable");
    if (!postToUi([host = ui_host_, pid, oid](IUiHostBridge&) { host->openExternalOverlay(pid, oid); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> openExternal(std::string_view url_utf8) override {
    const std::wstring wu = utf::utf8ToWide(url_utf8);
    if (!postToUi([wu](IUiHostBridge& b) { b.openLink(wu); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<nlohmann::json> listWorkspaces() override {
    nlohmann::json out = nlohmann::json::object();
    const bool ok = runCtrlSync([&](AppController& c) { out = c.buildWorkspacesJsonSnapshot(); });
    if (!ok) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    return out;
  }

  Result<nlohmann::json> addWorkspace(std::string_view kind,
                                      std::string_view target_mode_id,
                                      std::string_view target_group_id,
                                      std::stop_token) override {
    const std::string k(kind);
    const std::string mid(target_mode_id);
    const std::string gid(target_group_id);
    if (k == "ssh") {
      if (!postCtrl([mid, gid](AppController& c) { c.openSshWorkspaceModalForGroup(mid, gid); })) {
        return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
      }
      return nlohmann::json{{"ok", true}, {"openedModal", true}};
    }
    nlohmann::json res = nlohmann::json{{"cancelled", true}};
    const bool ok = runCtrlSync([&](AppController& c) {
      res = c.pickAndAddWorkspaceFolderForGroup(mid, gid);
    });
    if (!ok) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    return res;
  }

  Result<void> renameWorkspace(std::string_view key_or_id, std::string_view new_name) override {
    const std::string target(key_or_id);
    const std::wstring wname = utf::utf8ToWide(new_name);
    Result<void> out = Result<void>::success();
    if (!runCtrlSync([&](AppController& c) { out = c.renameWorkspaceDirect(target, wname); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    if (!out) return out.error();
    return Result<void>::success();
  }

  Result<void> removeWorkspace(std::string_view key_or_id) override {
    const std::string target(key_or_id);
    Result<void> out = Result<void>::success();
    if (!runCtrlSync([&](AppController& c) { out = c.removeWorkspaceDirect(target); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    if (!out) return out.error();
    return Result<void>::success();
  }

  Result<void> reorderWorkspace(std::string_view src_key,
                                std::string_view dst_key,
                                bool insert_after) override {
    const std::string s(src_key), d(dst_key);
    Result<void> out = Result<void>::success();
    if (!runCtrlSync([&](AppController& c) { out = c.reorderWorkspace(s, d, insert_after); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    if (!out) return out.error();
    return Result<void>::success();
  }

  Result<nlohmann::json> updateWorkspaceEnvironment(const nlohmann::json& params) override {
    Result<nlohmann::json> out = nlohmann::json::object();
    if (!runCtrlSync([&](AppController& c) { out = c.updateWorkspaceEnvironment(params); }))
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    if (!out) return out.error();
    return out.value();
  }
  Result<nlohmann::json> checkWorkspaceResources(const nlohmann::json& params) override {
    Result<nlohmann::json> out = nlohmann::json::object();
    if (!runCtrlSync([&](AppController& c) { out = c.checkWorkspaceResources(params); }))
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    if (!out) return out.error();
    return out.value();
  }
  Result<void> revealWorkspace(std::string_view path_utf8) override {
    const std::string p(path_utf8);
    if (!postCtrl([p](AppController& c) { c.revealWorkspaceInExplorer(p); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> openWorkspaceInApp(std::string_view app_id, std::string_view path_utf8) override {
    const std::string aid(app_id), p(path_utf8);
    if (!postCtrl([aid, p](AppController& c) { c.openWorkspaceInApp(aid, p); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<nlohmann::json> listSessions(const nlohmann::json& filter) override {
    Result<nlohmann::json> out = nlohmann::json::object();
    const bool ok = runCtrlSync([&](AppController& c) { out = c.buildSessionsJsonSnapshot(filter); });
    if (!ok) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    if (!out) return out.error();
    return out.value();
  }

  Result<nlohmann::json> getActiveSession() override {
    nlohmann::json out = nlohmann::json::object();
    const bool ok = runCtrlSync([&](AppController& c) { out = c.buildActiveSessionJson(); });
    if (!ok) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    return out;
  }

  Result<void> createSessionInWorkspace(std::string_view workspace_path) override {
    const std::string ws(workspace_path);
    Result<void> out = Result<void>::success();
    if (!runCtrlSync([&](AppController& c) {
          c.navigateMainPage(MainPage::Chat, {});
          if (ws.empty()) c.createNewSession();
          else out = c.createSessionInWorkspaceChecked(ws);
        })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    if (!out) return out.error();
    return Result<void>::success();
  }

  Result<void> archiveSession(std::string_view session_id, bool archived) override {
    const std::string sid(session_id);
    if (!postCtrl([sid, archived](AppController& c) { c.setSessionArchived(sid, archived); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> pinSession(std::string_view session_id, bool pinned) override {
    const std::string sid(session_id);
    Result<void> out = Result<void>::success();
    if (!runCtrlSync([&](AppController& c) { out = c.setSessionPinnedDirect(sid, pinned); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    if (!out) return out.error();
    return Result<void>::success();
  }

  Result<void> renameSession(std::string_view session_id, std::string_view new_title) override {
    const std::string sid(session_id);
    const std::wstring wtitle = utf::utf8ToWide(new_title);
    if (!postCtrl([sid, wtitle](AppController& c) { c.renameSessionDirect(sid, wtitle); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  std::optional<nlohmann::json> getHostEventSnapshot(std::string_view topic) override {
    std::optional<nlohmann::json> out;
    const std::string t(topic);
    const bool ok = runCtrlSync([&](AppController& c) {
      if (t == "workspaces_changed") out = c.buildWorkspacesJsonSnapshot();
      else if (t == "active_session_changed") out = c.buildActiveSessionJson();
      else if (t == "active_page_changed") out = c.buildActivePageJson();
      else if (t == "session_lifecycle") {
        auto snap = c.buildSessionsJsonSnapshot({{"includeArchived", false}, {"limit", 200}});
        if (snap) out = snap.value();
      }
    });
    return ok ? out : std::nullopt;
  }

  Result<nlohmann::json> getUiContext() override {
    nlohmann::json out = nlohmann::json::object();
    const bool ok = runCtrlSync([&](AppController& c) {
      const auto& cfg = c.config();
      out = {{"darkTheme", c.isDarkTheme()},
             {"english", c.isEnglish()},
             {"themePreference", cfg.theme_preference},
             {"language", cfg.language}};
    });
    if (!ok) return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    out["revision"] = ui_context_revision_.load(std::memory_order_acquire);
    return out;
  }

  void notifyUiContextChanged() override {
    ui_context_revision_.fetch_add(1, std::memory_order_acq_rel);
  }

  Result<void> openSettings() override {
    if (!postCtrl([](AppController& c) { c.openSettings(SettingsSection::General); })) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    return Result<void>::success();
  }

  Result<void> openSettingsSection(std::string_view section) override {
    const std::string target(section);
    // 省略或空串保持打开默认通用设置；非空 section 在 UI 线程同步校验后再跳转，未知 id 绝不改变当前页面
    if (target.empty()) {
      if (!postCtrl([](AppController& c) { c.openSettings(SettingsSection::General); })) {
        return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
      }
      return Result<void>::success();
    }

    bool opened = false;
    bool host_ready = false;
    const bool ran = runCtrlSync([&](AppController& c) {
      host_ready = true;
      const bool builtin = target == "account" || target == "models" || target == "presets" ||
                           target == "ssh" || target == "general";
      bool known = builtin;
      if (!known && ui_host_ != nullptr) {
        // settings.section 账本只读查询不依赖 WebView 物化，与 openSettingsById 使用同一来源
        for (const auto& entry : ui_host_->settingsSectionEntries()) {
          if (entry.id == target) {
            known = true;
            break;
          }
        }
      }
      if (!known) return;
      c.openSettingsById(target);
      opened = true;
    });
    if (!ran || !host_ready) {
      return Error::make(ErrorDomain::Internal, "HOST_UNAVAILABLE", "Desktop UI host is shutting down");
    }
    if (!opened) {
      return Error::make(ErrorDomain::Format, "settings/section-not-found",
                         "Unknown settings section: \"" + target + "\"");
    }
    return Result<void>::success();
  }

  Result<std::string> readClipboardText() override {
    std::string text;
    if (!plugin::cua::readClipboardTextUtf8(text)) {
      return Error::make(ErrorDomain::Io, "CLIPBOARD_READ_FAILED", "Cannot read text from the system clipboard");
    }
    return text;
  }

  Result<void> writeClipboardText(std::string_view text_utf8) override {
    if (!plugin::cua::writeClipboardTextUtf8(text_utf8)) {
      return Error::make(ErrorDomain::Io, "CLIPBOARD_WRITE_FAILED", "Cannot write text to the system clipboard");
    }
    return Result<void>::success();
  }

 private:
  bool postToUi(std::function<void(IUiHostBridge&)> fn) const {
    if (!alive_ || !alive_->load(std::memory_order_acquire)) return false;
    std::scoped_lock lk(*bridge_mu_);
    IUiHostBridge* b = *bridge_slot_;
    if (!b || !alive_->load(std::memory_order_acquire)) return false;
    b->postUi([alive = alive_, mu = bridge_mu_, slot = bridge_slot_, fn = std::move(fn)]() {
      std::scoped_lock ulk(*mu);
      if (!alive->load(std::memory_order_acquire) || !*slot) return;
      fn(**slot);
    });
    return true;
  }

  bool postCtrl(std::function<void(AppController&)> fn) const {
    return postToUi([ctrl_slot = host_ctrl_slot_, fn = std::move(fn)](IUiHostBridge&) {
      if (!ctrl_slot) return;
      if (auto c = ctrl_slot->lock()) fn(*c);
    });
  }

  bool runOnUiSync(const std::function<void(IUiHostBridge&)>& fn) const {
    if (!alive_ || !alive_->load(std::memory_order_acquire)) return false;
    if (std::this_thread::get_id() == ui_thread_id_) {
      std::scoped_lock lk(*bridge_mu_);
      if (!*bridge_slot_) return false;
      fn(**bridge_slot_);
      return true;
    }

    struct WaitState {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      bool running = false;
      bool abandoned = false;
    };
    auto st = std::make_shared<WaitState>();
    const bool posted = postToUi([st, &fn](IUiHostBridge& b) {
      {
        std::scoped_lock lk(st->mu);
        if (st->abandoned) return;
        st->running = true;
      }
      fn(b);
      std::scoped_lock lk(st->mu);
      st->running = false;
      st->done = true;
      st->cv.notify_all();
    });
    if (!posted) return false;

    std::unique_lock lk(st->mu);
    while (!st->done && alive_->load(std::memory_order_acquire)) {
      st->cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    if (!st->done) {
      st->abandoned = true;
      st->cv.wait(lk, [&]() { return !st->running; });
      return false;
    }
    return true;
  }

  bool runCtrlSync(const std::function<void(AppController&)>& fn) const {
    bool called = false;
    const bool ok = runOnUiSync([&](IUiHostBridge&) {
      if (!host_ctrl_slot_) return;
      if (auto c = host_ctrl_slot_->lock()) {
        fn(*c);
        called = true;
      }
    });
    return ok && called;
  }

  std::shared_ptr<std::atomic<bool>> alive_;
  std::mutex* bridge_mu_ = nullptr;
  IUiHostBridge** bridge_slot_ = nullptr;
  std::weak_ptr<AppController>* host_ctrl_slot_ = nullptr;
  PluginModalHost* modal_host_ = nullptr;
  UiPluginHost* ui_host_ = nullptr;
  std::thread::id ui_thread_id_;
  std::atomic<uint64_t> ui_context_revision_{0};
};

void renderExternalPluginErrorView(const std::string& plugin_id,
                                   const std::string& last_error,
                                   bool en,
                                   const DshPalette& pal,
                                   IUiHostBridge& bridge) {
  el::ui::Column(
      el::Mod()
          .fillMaxSize()
          .padding(32.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        el::ui::Column(
            el::Mod()
                .maxSize(480.f, 320.f)
                .background(pal.bg_surface)
                .border(pal.border_card, 1.f)
                .radius(14.f)
                .padding(24.f)
                .gapSize(12.f)
                .alignItems(el::Align::Center),
            [&]() {
              renderDshIcon(DshIcon::InfoCircle, 28.f, pal.danger);
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 16.f;
              tf.weight = 600;
              el::ui::TextProps tp{trExt(en, L"插件进程已异常退出", L"Plugin process exited unexpectedly"),
                                   el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              tp.fontSpec = &tf;
              el::ui::Text(tp);

              if (!last_error.empty()) {
                el::ui::Box(
                    el::Mod().fillMaxWidth().background(pal.hover_danger).radius(8.f).padding(12.f, 8.f),
                    [&]() {
                      const std::wstring ew = utf::utf8ToWide(last_error);
                      el::FontSpec ef = el::Tok::font(el::Tk::kFontMono);
                      ef.size = 12.f;
                      el::ui::TextProps ep{ew, el::Tk::kFontMono, el::Tk::kColorDanger};
                      ep.fontSpec = &ef;
                      ep.selectable = true;
                      el::ui::Text(ep, el::Mod().fillMaxWidth());
                    });
              }

              el::ui::ButtonProps rb;
              rb.label = trExt(en, L"重启插件", L"Restart plugin");
              rb.type = el::ui::ButtonType::Primary;
              rb.size = el::ControlSize::Md;
              rb.onClick = [&bridge, plugin_id]() { bridge.restartPlugin(plugin_id); };
              el::ui::Button(rb);
            });
      });
}

}  // namespace

void UiPluginHost::initExternalPluginSupport() {
  if (!mgr_ || !alive_guard_) return;
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  if (reg) {
    ui_gateway_ = std::make_unique<PluginUiGateway>(reg, mgr_->hostServices().bus);
    ui_gateway_->updateUiContext(dshPalette(bridge_.isDarkTheme()), bridge_.isDarkTheme(), currentUiLanguageCode());
  }

  auto guard = alive_guard_;
  PluginModalHost::HostCallbacks mcb;
  mcb.post_ui = [guard](std::function<void()> fn) {
    std::scoped_lock lk(guard->mu);
    if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
      guard->bridge->postUi(std::move(fn));
    }
  };
  mcb.is_other_modal_open = [this, guard]() -> bool {
    auto checkOpen = [](const AppController& c) -> bool {
      return c.isSettingsOpen() || c.isShortcutsModalOpen() || c.isRenameModalOpen() ||
             c.isSshWorkspaceModalOpen() || c.isSignInModalOpen() ||
             c.isSignOutModalOpen() || c.isQuitConfirmModalOpen() || c.isMcpImportModalOpen() ||
             c.isChatImportModalOpen() || c.sidebarActionModal().kind != SidebarModalKind::None;
    };
    if (!guard->alive.load(std::memory_order_acquire)) return false;
    if (std::this_thread::get_id() == ui_thread_id_) {
      auto c = host_ctrl_.lock();
      return c ? checkOpen(*c) : false;
    }
    // 跨线程安全封送至 UI 线程查询内置弹窗状态，避免直接竞态读取 AppController 成员
    struct Probe {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      bool open = false;
    };
    auto probe = std::make_shared<Probe>();
    {
      std::scoped_lock lk(guard->mu);
      if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return false;
      auto weak_ctrl = host_ctrl_;
      guard->bridge->postUi([probe, weak_ctrl, checkOpen]() {
        bool res = false;
        if (auto c = weak_ctrl.lock()) res = checkOpen(*c);
        {
          std::scoped_lock plk(probe->mu);
          probe->open = res;
          probe->done = true;
        }
        probe->cv.notify_all();
      });
    }
    std::unique_lock plk(probe->mu);
    probe->cv.wait_for(plk, std::chrono::milliseconds(1'000), [&]() {
      return probe->done || !guard->alive.load(std::memory_order_acquire);
    });
    return probe->open;
  };
  mcb.is_english = [guard]() -> bool {
    std::scoped_lock lk(guard->mu);
    return (guard->alive.load(std::memory_order_acquire) && guard->bridge) ? guard->bridge->isEnglish() : false;
  };
  mcb.request_recompose = [guard]() {
    std::scoped_lock lk(guard->mu);
    if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
      guard->bridge->postUi([guard]() {
        std::scoped_lock ulk(guard->mu);
        if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
          guard->bridge->requestRecompose();
        }
      });
    }
  };
  modal_host_ = std::make_unique<PluginModalHost>(std::move(mcb));

  auto alive_flag = std::shared_ptr<std::atomic<bool>>(alive_guard_, &alive_guard_->alive);
  external_host_actions_ = std::make_shared<ExternalPluginHostActionsImpl>(
      std::move(alive_flag), &alive_guard_->mu, &alive_guard_->bridge, &host_ctrl_, modal_host_.get(), this,
      ui_thread_id_);
  mgr_->services().put<plugin::ExternalPluginHostActions>(external_host_actions_);
}

void UiPluginHost::shutdownExternalPluginSupport() {
  if (modal_host_) modal_host_->cancelAll();
  {
    std::scoped_lock lk(surface_mu_);
    surface_.reset();
    settings_surface_.reset();
    seat_surfaces_.clear();
    surface_intent_handler_ = {};
    surface_broker_.reset();
    surface_registrations_.clear();
    surface_signatures_.clear();
    surface_ready_ = false;
  }
  if (ui_gateway_) ui_gateway_->stop();
  std::scoped_lock lk(external_wv_mu_);
  external_webviews_.clear();
}

bool UiPluginHost::hasActivePluginModal() const noexcept {
  return modal_host_ && modal_host_->hasOpenModal();
}

bool UiPluginHost::closeTopmostPluginModal() {
  return modal_host_ && modal_host_->closeTopmost();
}

void UiPluginHost::renderPluginModals(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  if (modal_host_) modal_host_->render(ctrl, pal);
}

std::shared_ptr<plugin::UiContributionStore> UiPluginHost::uiContributions() const {
  return mgr_ ? mgr_->services().get<plugin::UiContributionStore>() : nullptr;
}

void UiPluginHost::dispatchSlotAction(std::string_view plugin_id,
                                      std::string_view slot,
                                      std::string_view action,
                                      const nlohmann::json& payload) {
  if (!mgr_ || plugin_id.empty()) return;
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  if (!reg) return;
  auto entry = reg->find(plugin_id);
  if (!entry || !entry->endpoint) return;
  entry->endpoint->notifySlotAction(slot, action, payload);
}

void UiPluginHost::openExternalOverlay(std::string_view plugin_id, std::string_view overlay_id) {
  if (!mgr_ || !ui_gateway_ || !modal_host_) return;
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  if (!reg) return;
  plugin::PluginOverlayDecl decl;
  auto entry = reg->findByOverlay(plugin_id, overlay_id, &decl);
  if (!entry) return;
  if (!ui_gateway_->ensureStarted()) return;
  ui_gateway_->updateUiContext(dshPalette(bridge_.isDarkTheme()), bridge_.isDarkTheme(), currentUiLanguageCode());
  const std::wstring title = translateUtf8Pair(decl.title_zh, decl.title_en);
  const std::string url = ui_gateway_->pageUrl(entry->plugin_id, decl.entry);
  modal_host_->openWebOverlay(entry->plugin_id, decl.overlay_id, title, url, decl.width, decl.height);
}

void UiPluginHost::releaseExternalWebViewsForPlugin(std::string_view plugin_id) {
  std::scoped_lock lk(external_wv_mu_);
  for (auto it = external_webviews_.begin(); it != external_webviews_.end();) {
    if (it->second.plugin_id == plugin_id) it = external_webviews_.erase(it);
    else ++it;
  }
}

void UiPluginHost::notifyUiContextChanged() {
  const bool dark = bridge_.isDarkTheme();
  const bool en = bridge_.isEnglish();
  const std::string lang = currentUiLanguageCode();
  {
    std::scoped_lock lk(surface_mu_);
    if (surface_broker_) surface_broker_->setLocale(lang);
    if (surface_) surface_->setTheme(dark ? "dark" : "light");
    if (settings_surface_) settings_surface_->setTheme(dark ? "dark" : "light");
    for (auto& [key, seat] : seat_surfaces_) {
      if (seat) seat->setTheme(dark ? "dark" : "light");
    }
  }
  // 设置分区的条目标题随语言重建；slot broker 自身已推送新 locale 快照。
  refreshSurfaceSlots();
  if (external_host_actions_) external_host_actions_->notifyUiContextChanged();
  if (ui_gateway_) {
    ui_gateway_->updateUiContext(dshPalette(dark), dark, lang);
  }
  if (mgr_ && mgr_->hostServices().bus) {
    mgr_->hostServices().bus->publish(plugin::PluginUiContextChangedEvent{dark, en});
  }
}

std::vector<PluginNavDescriptor> UiPluginHost::activeNavPages() const {
  std::vector<PluginNavDescriptor> out;
  if (!mgr_) return out;
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  if (!reg) return out;

  for (const auto& entry : reg->list()) {
    std::string fallback_icon;
    if (auto info = mgr_->getPluginInfo(entry.plugin_id)) {
      fallback_icon = info->manifest.icon;
    }
    for (const auto& np : entry.nav_pages) {
      PluginNavDescriptor desc;
      desc.page_id = np.page_id;
      desc.title_zh = utf::utf8ToWide(np.title_zh.empty() ? np.page_id : np.title_zh);
      desc.title_en = utf::utf8ToWide(np.title_en.empty() ? np.title_zh : np.title_en);
      desc.icon = DshIcon::Sparkle;
      desc.icon_svg = !np.icon_svg.empty() ? np.icon_svg : fallback_icon;
      desc.default_pinned = np.default_pinned;
      out.push_back(std::move(desc));
    }
  }
  return out;
}

void UiPluginHost::renderPluginMainPage(std::string_view page_id,
                                        const DshPalette& pal,
                                        el::State<double> last_drag_click) {
  if (!mgr_) {
    bridge_.navigateMainPage(MainPage::Plugins);
    return;
  }
  if (page_id == "__surface__") {
    renderSurfacePage(pal);
    return;
  }
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  plugin::PluginNavPageDecl decl;
  std::optional<plugin::ExternalPluginUiEntry> entry =
      reg ? reg->findByNavPage(page_id, &decl) : std::nullopt;
  if (!entry) {
    bridge_.navigateMainPage(MainPage::Plugins);
    return;
  }

  const bool en = bridge_.isEnglish();
  const auto info = mgr_->getPluginInfo(entry->plugin_id);
  const std::wstring title_w = translateUtf8Pair(decl.title_zh, decl.title_en);
  const std::string icon_svg = !decl.icon_svg.empty() ? decl.icon_svg : (info ? info->manifest.icon : std::string{});

  std::shared_ptr<el::ui::WebViewController> wv_ctrl;
  {
    const std::string slot_key = "nav:" + decl.page_id;
    std::scoped_lock lk(external_wv_mu_);
    auto& slot = external_webviews_[slot_key];
    if (!slot.ctrl || slot.plugin_id != entry->plugin_id) {
      slot.plugin_id = entry->plugin_id;
      slot.ctrl = el::ui::WebViewController::create();
    }
    wv_ctrl = slot.ctrl;
  }

  el::ui::Column(
      el::Mod().fillMaxHeight().growWeight(1.f).background(pal.bg_canvas).clipContent(),
      [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(40.f)
                .padding(16.f, 0.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center)
                .background(pal.bg_canvas),
            [last_drag_click](el::Event& ev) { return handleTitleBarDragOrMaximize(last_drag_click, ev); },
            [&]() {
              if (!renderCustomSvgIcon(icon_svg, 16.f, pal.text_primary)) {
                renderDshIcon(DshIcon::Sparkle, 16.f, pal.text_primary);
              }
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 13.5f;
              tf.weight = 500;
              el::ui::TextProps tp{title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              tp.fontSpec = &tf;
              tp.maxLines = 1;
              tp.ellipsis = true;
              el::ui::Text(tp, el::Mod().growWeight(1.f));

              renderSmallIconBtn(
                  26.f,
                  [&]() { renderDshIcon(DshIcon::Refresh, 14.f, pal.text_secondary); },
                  [wv_ctrl]() { if (wv_ctrl) wv_ctrl->reload(); },
                  false, 6.f);
              renderSmallIconBtn(
                  26.f,
                  [&]() { renderDshIcon(DshIcon::WrenchTool, 13.5f, pal.text_secondary); },
                  [wv_ctrl]() { if (wv_ctrl) wv_ctrl->openDevTools(); },
                  false, 6.f);
            });
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));

        if (info && info->state == plugin::PluginState::Failed) {
          renderExternalPluginErrorView(entry->plugin_id, info->last_error, en, pal, bridge_);
          return;
        }

        if (!ui_gateway_) {
          renderExternalPluginErrorView(entry->plugin_id, "Plugin UI gateway unavailable", en, pal, bridge_);
          return;
        }
        auto started = ui_gateway_->ensureStarted();
        if (!started) {
          renderExternalPluginErrorView(entry->plugin_id, started.error().message, en, pal, bridge_);
          return;
        }
        ui_gateway_->updateUiContext(pal, bridge_.isDarkTheme(), currentUiLanguageCode());

        const std::wstring url_w = utf::utf8ToWide(ui_gateway_->pageUrl(entry->plugin_id, decl.entry));
        el::ui::Key(fnv1a64Ext("ext_nav_wv:" + entry->plugin_id + ":" + decl.page_id), [&]() {
          el::ui::NativeWebViewProps wp;
          wp.url = url_w;
          wp.controller = wv_ctrl;
          wp.visible = (wv_ctrl && wv_ctrl->isCompositionMode()) || !bridge_.isModalObscuringWebView();
          wp.showToolbar = false;
          wp.devTools = true;
          wp.airspaceAutoHide = true;
          wp.onNewWindowRequested = [this](const std::wstring& u) { bridge_.openLink(u); };
          el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().growWeight(1.f));
        });
      });
}

void UiPluginHost::appendExternalDockTabs(std::vector<PluginDockTabDescriptor>& out) const {
  if (!mgr_) return;
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  if (!reg) return;
  for (const auto& entry : reg->list()) {
    for (const auto& dt : entry.dock_tabs) {
      out.push_back({utf::utf8ToWide(dt.kind),
                     utf::utf8ToWide(dt.title_zh.empty() ? dt.kind : dt.title_zh),
                     utf::utf8ToWide(dt.title_en.empty() ? dt.title_zh : dt.title_en)});
    }
  }
}

bool UiPluginHost::renderExternalDockTab(std::wstring_view tab_kind, const DshPalette& pal) {
  if (!mgr_ || !ui_gateway_) return false;
  auto reg = mgr_->services().get<plugin::ExternalPluginUiRegistry>();
  if (!reg) return false;
  const std::string kind_u8 = utf::wideToUtf8(tab_kind);
  plugin::PluginDockTabDecl decl;
  auto entry = reg->findByDockTab(kind_u8, &decl);
  if (!entry) return false;

  const bool en = bridge_.isEnglish();
  if (auto info = mgr_->getPluginInfo(entry->plugin_id); info && info->state == plugin::PluginState::Failed) {
    renderExternalPluginErrorView(entry->plugin_id, info->last_error, en, pal, bridge_);
    return true;
  }

  auto started = ui_gateway_->ensureStarted();
  if (!started) {
    renderExternalPluginErrorView(entry->plugin_id, started.error().message, en, pal, bridge_);
    return true;
  }
  ui_gateway_->updateUiContext(pal, bridge_.isDarkTheme(), currentUiLanguageCode());

  std::shared_ptr<el::ui::WebViewController> wv_ctrl;
  {
    const std::string slot_key = "dock:" + kind_u8;
    std::scoped_lock lk(external_wv_mu_);
    auto& slot = external_webviews_[slot_key];
    if (!slot.ctrl || slot.plugin_id != entry->plugin_id) {
      slot.plugin_id = entry->plugin_id;
      slot.ctrl = el::ui::WebViewController::create();
    }
    wv_ctrl = slot.ctrl;
  }

  const std::wstring url_w = utf::utf8ToWide(ui_gateway_->pageUrl(entry->plugin_id, decl.entry));
  el::ui::Key(fnv1a64Ext("ext_dock_wv:" + entry->plugin_id + ":" + kind_u8), [&]() {
    el::ui::NativeWebViewProps wp;
    wp.url = url_w;
    wp.controller = wv_ctrl;
    wp.visible = (wv_ctrl && wv_ctrl->isCompositionMode()) || !bridge_.isModalObscuringWebView();
    wp.showToolbar = false;
    wp.devTools = true;
    wp.airspaceAutoHide = true;
    wp.onNewWindowRequested = [this](const std::wstring& u) { bridge_.openLink(u); };
    el::ui::NativeWebView(wp, el::Mod().fillMaxSize());
  });
  return true;
}

}  // namespace dsh::ui
