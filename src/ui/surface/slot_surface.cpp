#include "ui/surface/slot_surface.h"

#include "base/utf.h"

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

}  // namespace

SlotSurface::SlotSurface(std::shared_ptr<SlotBroker> broker)
    : broker_(std::move(broker)), controller_(el::ui::WebViewController::create()) {
  el::WebViewCallbacks callbacks;
  callbacks.onMessage = [this](const std::wstring& message) { handleMessage(message); };
  callbacks.onReady = [this](bool ready, const std::wstring&) {
    if (!ready) return;
    pushSnapshot();
  };
  controller_->setPersistentCallbacks(std::move(callbacks));
  controller_->setHtml(surfaceHtmlWide());
  if (broker_) {
    listener_id_ = broker_->addChangeListener([this](const nlohmann::json& snapshot) { publish(snapshot); });
  }
}

SlotSurface::~SlotSurface() {
  if (broker_ && listener_id_ != 0) broker_->removeChangeListener(listener_id_);
  if (controller_) controller_->setPersistentCallbacks({});
}

void SlotSurface::setIntentHandler(std::function<void(const nlohmann::json&)> handler) {
  intent_handler_ = std::move(handler);
}

void SlotSurface::setTheme(std::string_view theme) {
  theme_ = theme == "light" ? "light" : "dark";
  nlohmann::json message = {{"type", "dsh.surface.theme"}, {"protocol", SlotBroker::kProtocol}, {"theme", theme_}};
  post(std::move(message));
}

void SlotSurface::pushSnapshot() {
  if (!broker_) return;
  publish(broker_->snapshot());
}

void SlotSurface::publish(const nlohmann::json& snapshot) {
  nlohmann::json message = {
      {"type", "dsh.surface.snapshot"},
      {"protocol", SlotBroker::kProtocol},
      {"theme", theme_},
      {"snapshot", snapshot},
  };
  post(std::move(message));
}

void SlotSurface::post(nlohmann::json message) {
  if (!controller_) return;
  controller_->postMessage(utf::utf8ToWide(message.dump()));
}

void SlotSurface::handleMessage(const std::wstring& message) {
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
    pushSnapshot();
  } else if (type == "dsh.surface.intent") {
    last_intent_ = parsed;
    if (intent_handler_) intent_handler_(parsed);
  }
}

}  // namespace dsh::ui