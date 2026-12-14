#pragma once

#include "base/result.h"
#include "el/ui.h"
#include "ui/theme/dsh_theme.h"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

class AppController;
class PluginUiGateway;

// 通用外部插件原生模态框宿主（QuickPick / FormModal / Confirm + 独立 WebView 浮窗）：
// - 非阻塞帧状态机：工作线程等待 promise/cv，UI 线程仅渲染并由用户交互唤醒；
// - 单模态排他 + 严格先清空槽位再唤醒等待线程，确保 QuickPick -> FormModal 连环衔接零竞态；
// - 绑定 owner_plugin_id，插件停用/崩溃或宿主停机时自动回收，杜绝幽灵弹窗与关机死锁。
class PluginModalHost {
public:
  struct HostCallbacks {
    std::function<void(std::function<void()>)> post_ui;
    std::function<bool()> is_other_modal_open;
    std::function<bool()> is_english;
    std::function<void()> request_recompose;
  };

  explicit PluginModalHost(HostCallbacks cb);
  ~PluginModalHost();

  bool hasOpenModal() const noexcept;

  // 在工作线程同步等待用户完成原生模态交互（禁止在 UI 线程调用阻塞等待）
  Result<nlohmann::json> showQuickPick(std::string_view owner_plugin_id,
                                       const nlohmann::json& spec,
                                       std::stop_token stop);
  Result<nlohmann::json> showFormModal(std::string_view owner_plugin_id,
                                       const nlohmann::json& spec,
                                       std::stop_token stop);
  Result<nlohmann::json> showConfirm(std::string_view owner_plugin_id,
                                     const nlohmann::json& spec,
                                     std::stop_token stop);

  // 打开/关闭插件声明的独立 WebView 浮窗
  void openWebOverlay(std::string plugin_id,
                      std::string overlay_id,
                      std::wstring title,
                      std::string url,
                      int width,
                      int height);
  void closeWebOverlay();

  // 插件停用/崩溃或宿主关机时强制回收弹窗并唤醒挂起工作线程
  void cancelForPlugin(std::string_view plugin_id);
  void cancelAll();
  bool closeTopmost();

  // 在顶层工作台渲染当前活跃的插件原生弹窗与 WebView 浮窗
  void render(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

private:
  enum class ModalKind : uint8_t { QuickPick, FormModal, Confirm };

  struct QuickPickItem {
    std::string id;
    std::wstring label;
    std::wstring description;
    std::string color;
    std::string icon;
    bool checked = false;
    bool disabled = false;
  };

  struct FormField {
    std::string key;
    std::string kind;  // "text" | "color_palette" | "icon_picker" | "toggle" | "select"
    std::wstring label;
    std::wstring placeholder;
    bool required = false;
    bool trim = true;
    size_t max_length = 120;
    std::vector<std::wstring> forbidden_values;
    std::vector<el::ui::SelectOption> select_options;
    std::wstring text_value;
    std::string str_value;
    bool bool_value = false;
  };

  struct ActiveModal {
    uint64_t seq = 0;
    ModalKind kind = ModalKind::Confirm;
    std::string owner_plugin_id;
    std::wstring title;
    std::wstring subtitle;
    std::wstring confirm_label;
    std::wstring cancel_label;
    bool danger = false;

    // QuickPick 数据
    std::wstring search_placeholder;
    std::vector<QuickPickItem> qp_items;
    std::string create_action_id;
    std::wstring create_action_label;
    std::string secondary_action_id;
    std::wstring secondary_action_label;

    // FormModal 数据
    std::vector<FormField> fields;

    // 跨线程同步完成状态
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Result<nlohmann::json> outcome = nlohmann::json{{"cancelled", true}};
  };

  struct ActiveWebOverlay {
    std::string plugin_id;
    std::string overlay_id;
    std::wstring title;
    std::string url;
    int width = 760;
    int height = 560;
    std::shared_ptr<el::ui::WebViewController> wv_ctrl;
  };

  Result<nlohmann::json> runModalSync(std::shared_ptr<ActiveModal> req, std::stop_token stop);
  void finishActiveModal(uint64_t seq, Result<nlohmann::json> result);

  HostCallbacks cb_;
  mutable std::mutex mu_;
  uint64_t next_seq_ = 1;
  bool shutting_down_ = false;
  std::shared_ptr<ActiveModal> active_;
  std::optional<ActiveWebOverlay> web_overlay_;
};

}  // namespace dsh::ui
