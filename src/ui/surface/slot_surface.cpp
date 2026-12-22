#include "ui/surface/slot_surface.h"

#include "base/utf.h"

#include <algorithm>
#include <mutex>
#include <thread>
#include <utility>

namespace dsh::ui {

// 由 CMake EmbedBinary 从 res/surface/surface.html 生成（命名空间 dsh::ui）。
extern const uint8_t kSlotSurfaceHtml[];
extern const size_t kSlotSurfaceHtmlSize;

namespace {

const std::wstring& surfaceHtmlWide() {
  static const std::wstring html = utf::utf8ToWide(std::string_view(
      reinterpret_cast<const char*>(kSlotSurfaceHtml), kSlotSurfaceHtmlSize));
  return html;
}

uint64_t snapshotRevision(const nlohmann::json& snapshot) {
  if (!snapshot.is_object()) return 0;
  const auto it = snapshot.find("revision");
  if (it == snapshot.end() || !it->is_number_unsigned()) return 0;
  return it->get<uint64_t>();
}

}  // namespace

// 所有异步回调共享的存活核心：不包含 SlotSurface this 指针，析构后已复制回调仍可安全检查 alive。
struct SlotSurface::Core : std::enable_shared_from_this<Core> {
  Core(std::shared_ptr<SlotBroker> b, std::thread::id ui_id)
      : broker(std::move(b)), controller(el::ui::WebViewController::create()), ui_thread(ui_id) {}

  mutable std::mutex mu;
  bool alive = true;
  std::thread::id ui_thread;
  std::shared_ptr<SlotBroker> broker;
  std::shared_ptr<el::ui::WebViewController> controller;
  std::function<void(const nlohmann::json&)> intent_handler;
  std::string theme = "dark";
  std::string module_base;
  std::string view;
  nlohmann::json last_intent = nlohmann::json::object();
  el::WindowPostToken ui_token;

  // 待发最新快照：合并多次 broker 通知，保证 UI 线程只看到最新 revision。
  nlohmann::json pending_snapshot = nlohmann::json::object();
  uint64_t pending_revision = 0;
  bool has_pending = false;
  bool pending_force = false;
  bool flush_scheduled = false;
  uint64_t last_posted_revision = 0;

  void onBrokerSnapshot(const nlohmann::json& snapshot, bool force);
  void requestSnapshot(bool force);
  void scheduleFlush();
  void flushPending();
  bool dispatchToUi(std::function<void()> fn);
  void bindUiThread(el::WindowPostToken token);
  void setTheme(std::string_view value);
  void setModuleBase(std::string_view value);
  void postTheme();
  void handleMessage(const std::wstring& message);
};

bool SlotSurface::Core::dispatchToUi(std::function<void()> fn) {
  el::WindowPostToken token;
  {
    std::scoped_lock lk(mu);
    if (!alive) return false;
    token = ui_token;
  }
  if (token.valid() && el::postToWindow(token, fn, el::PostScope::CallbackOnly)) return true;
  // 没有可用窗口通道时，只有 UI 线程本身允许直接访问 WebView2。
  if (std::this_thread::get_id() == ui_thread) {
    fn();
    return true;
  }
  return false;
}

void SlotSurface::Core::bindUiThread(el::WindowPostToken token) {
  bool has_pending_now = false;
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
    ui_token = token;
    has_pending_now = has_pending && !flush_scheduled;
  }
  if (has_pending_now) scheduleFlush();
}

void SlotSurface::Core::scheduleFlush() {
  {
    std::scoped_lock lk(mu);
    if (!alive || flush_scheduled) return;
    flush_scheduled = true;
  }
  auto self = shared_from_this();
  if (!dispatchToUi([self]() { self->flushPending(); })) {
    std::scoped_lock lk(mu);
    flush_scheduled = false;
  }
}

void SlotSurface::Core::onBrokerSnapshot(const nlohmann::json& snapshot, bool force) {
  const uint64_t rev = snapshotRevision(snapshot);
  bool schedule = true;
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
    if (has_pending) {
      if (rev < pending_revision) return;
      if (rev == pending_revision) {
        if (!force) return;
        pending_force = true;
        // 同一 revision 的 force（页面 ready / 手动刷新）也必须补排一次 flush：
        // 无宿主或未就绪时 flush_scheduled 已复位，不补排就再也发不出去。
        schedule = !flush_scheduled;
      } else {
        pending_force = pending_force || force;
        pending_snapshot = snapshot;
        pending_revision = rev;
      }
    } else {
      if (!force && rev <= last_posted_revision) return;
      pending_force = force;
      pending_snapshot = snapshot;
      pending_revision = rev;
      has_pending = true;
    }
  }
  if (schedule) scheduleFlush();
}

void SlotSurface::Core::requestSnapshot(bool force) {
  std::shared_ptr<SlotBroker> b;
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
    b = broker;
  }
  if (b) onBrokerSnapshot(b->snapshot(), force);
}

void SlotSurface::Core::flushPending() {
  for (;;) {
    nlohmann::json snapshot;
    std::shared_ptr<el::ui::WebViewController> ctrl;
    std::string current_theme;
    std::string current_module_base;
    std::string current_view;
    uint64_t rev = 0;
    bool force = false;
    bool should_post = false;
    {
      std::scoped_lock lk(mu);
      if (!alive || !has_pending) {
        flush_scheduled = false;
        return;
      }
      snapshot = std::move(pending_snapshot);
      pending_snapshot = nlohmann::json::object();
      rev = pending_revision;
      force = pending_force;
      has_pending = false;
      pending_force = false;
      ctrl = controller;
      // 宿主不存在或 WebView2 尚未就绪时，postMessage 会进无界待发队列（WebViewController 与 WinWebViewHost 各自一份），
      // 必须只保留最新快照，等宿主就绪（页面 ready）再投递。
      if (!ctrl || !ctrl->isAvailable()) {
        // 待发快照留在 pending 状态，由 bindUiThread 或页面 ready 重新触发投递。
        has_pending = true;
        pending_snapshot = std::move(snapshot);
        pending_revision = rev;
        pending_force = force;
        flush_scheduled = false;
        return;
      }
      current_theme = theme;
      current_module_base = module_base;
      current_view = view;
      should_post = force || rev > last_posted_revision;
    }
    if (should_post) {
      nlohmann::json message = {
          {"type", "dsh.surface.snapshot"},
          {"protocol", SlotBroker::kProtocol},
          {"theme", current_theme},
          {"snapshot", snapshot},
          {"moduleBase", current_module_base},
          {"view", current_view},
      };
      // 仅在 UI 线程（flushPending 的调用方）访问 WebView2。
      ctrl->postMessage(utf::utf8ToWide(message.dump()));
      std::scoped_lock lk(mu);
      if (rev > last_posted_revision) last_posted_revision = rev;
    }
    {
      std::scoped_lock lk(mu);
      if (!alive || !has_pending) {
        flush_scheduled = false;
        return;
      }
    }
  }
}

void SlotSurface::Core::setTheme(std::string_view value) {
  const std::string next = value == "light" ? "light" : "dark";
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
    if (theme == next) return;
    theme = next;
  }
  auto self = shared_from_this();
  dispatchToUi([self]() { self->postTheme(); });
}

void SlotSurface::Core::setModuleBase(std::string_view value) {
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
    if (module_base == value) return;
    module_base = std::string(value);
  }
  requestSnapshot(true);
}

void SlotSurface::Core::postTheme() {
  nlohmann::json message;
  std::shared_ptr<el::ui::WebViewController> ctrl;
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
    message = {{"type", "dsh.surface.theme"}, {"protocol", SlotBroker::kProtocol}, {"theme", theme}};
    ctrl = controller;
  }
  // 未就绪时不投（快照本身带 theme，就绪后的首份快照会带上最新主题）。
  if (ctrl && ctrl->isAvailable()) ctrl->postMessage(utf::utf8ToWide(message.dump()));
}

void SlotSurface::Core::handleMessage(const std::wstring& message) {
  {
    std::scoped_lock lk(mu);
    if (!alive) return;
  }
  nlohmann::json parsed;
  try {
    parsed = nlohmann::json::parse(utf::wideToUtf8(message));
  } catch (...) {
    return;
  }
  if (!parsed.is_object()) return;
  const auto type_it = parsed.find("type");
  if (type_it == parsed.end() || !type_it->is_string()) return;
  const std::string& type = type_it->get_ref<const std::string&>();
  if (type == "dsh.surface.ready" || type == "dsh.surface.requestSnapshot") {
    // 页面刷新/重载后必须强制重发同一 revision 的快照。
    requestSnapshot(true);
  } else if (type == "dsh.surface.intent" || type == "dsh.surface.storeAction") {
    // Store action 与 intent 走同一受控回传通道；原生 handler 负责实际修改 Store 状态。
    std::function<void(const nlohmann::json&)> handler;
    {
      std::scoped_lock lk(mu);
      if (!alive) return;
      last_intent = parsed;
      handler = intent_handler;
    }
    if (handler) handler(parsed);
  }
}

SlotSurface::SlotSurface(std::shared_ptr<SlotBroker> broker)
    : core_(std::make_shared<Core>(std::move(broker), std::this_thread::get_id())) {
  std::weak_ptr<Core> weak = core_;
  el::WebViewCallbacks callbacks;
  callbacks.onMessage = [weak](const std::wstring& message) {
    if (auto c = weak.lock()) {
      c->dispatchToUi([c, message]() { c->handleMessage(message); });
    }
  };
  callbacks.onReady = [weak](bool ready, const std::wstring&) {
    if (!ready) return;
    if (auto c = weak.lock()) {
      c->dispatchToUi([c]() { c->requestSnapshot(true); });
    }
  };
  core_->controller->setPersistentCallbacks(std::move(callbacks));
  core_->controller->setHtml(surfaceHtmlWide());
  if (auto token = el::currentWindowPostToken(); token.valid()) core_->bindUiThread(token);
  if (core_->broker) {
    listener_id_ = core_->broker->addChangeListener([weak](const nlohmann::json& snapshot) {
      if (auto c = weak.lock()) c->onBrokerSnapshot(snapshot, false);
    });
  }
}

SlotSurface::~SlotSurface() {
  auto core = core_;
  std::shared_ptr<SlotBroker> broker;
  std::shared_ptr<el::ui::WebViewController> controller;
  {
    std::scoped_lock lk(core->mu);
    // 先让所有在途异步回调看到 alive=false，再摘监听/清 WebView 回调。
    core->alive = false;
    core->intent_handler = {};
    core->ui_token = {};
    core->has_pending = false;
    core->pending_force = false;
    core->pending_snapshot = nlohmann::json::object();
    broker = core->broker;
    controller = core->controller;
  }
  if (broker && listener_id_ != 0) broker->removeChangeListener(listener_id_);
  listener_id_ = 0;
  if (controller) controller->setPersistentCallbacks({});
}

const std::shared_ptr<el::ui::WebViewController>& SlotSurface::controller() const noexcept {
  return core_->controller;
}

std::shared_ptr<SlotBroker> SlotSurface::broker() const noexcept {
  return core_->broker;
}

void SlotSurface::bindUiThread(el::WindowPostToken token) {
  core_->bindUiThread(token);
}

void SlotSurface::bindToCurrentWindow() {
  if (auto token = el::currentWindowPostToken(); token.valid()) core_->bindUiThread(token);
}

void SlotSurface::setIntentHandler(std::function<void(const nlohmann::json&)> handler) {
  std::scoped_lock lk(core_->mu);
  if (core_->alive) core_->intent_handler = std::move(handler);
}

void SlotSurface::setTheme(std::string_view theme) {
  core_->setTheme(theme);
}

void SlotSurface::setModuleBase(std::string_view base_url) {
  core_->setModuleBase(base_url);
}

void SlotSurface::setView(std::string_view slot_key) {
  {
    std::scoped_lock lk(core_->mu);
    if (!core_->alive || core_->view == slot_key) return;
    core_->view = std::string(slot_key);
  }
  core_->requestSnapshot(true);
}

void SlotSurface::pushSnapshot() {
  core_->requestSnapshot(true);
}

const std::string& SlotSurface::theme() const noexcept {
  return core_->theme;
}

const nlohmann::json& SlotSurface::lastIntent() const noexcept {
  return core_->last_intent;
}

}  // namespace dsh::ui
