#include "ui/views/plugins/cua_pip_window.h"

#include "ui/state/app_controller.h"
#include "plugin/services/cua_service.h"
#include "ui/views/plugins/cua_cast_window.h"

namespace dsh::ui {

// 悬浮预览由 CuaLocalCastManager 负责；本类保留应用生命周期入口并转发同步请求
struct CuaPipController::Impl {
  el::App* app = nullptr;
  std::unique_ptr<CuaLocalCastManager> local_cast;
};

CuaPipController::CuaPipController(el::App* app) : impl_(std::make_shared<Impl>()) {
  impl_->app = app;
  impl_->local_cast = std::make_unique<CuaLocalCastManager>(app);
}

CuaPipController::~CuaPipController() { shutdown(); }

void CuaPipController::setApp(el::App* app) {
  impl_->app = app;
  if (impl_->local_cast) impl_->local_cast->setApp(app);
}

void CuaPipController::closeWindow() {
  if (impl_->local_cast) impl_->local_cast->closeAll();
}

void CuaPipController::shutdown() {
  if (impl_->local_cast) impl_->local_cast->shutdown();
  impl_->app = nullptr;
}

void CuaPipController::syncWithController(const std::shared_ptr<AppController>& ctrl) {
  if (!impl_->app || !ctrl) return;
  auto svc = ctrl->pluginManager().services().get<plugin::CuaAccessService>();
  if (!svc) {
    if (impl_->local_cast) impl_->local_cast->closeAll();
    return;
  }
  if (impl_->local_cast) impl_->local_cast->syncWithController(ctrl, svc, svc->isPreviewBlocked());
}

}  // namespace dsh::ui
