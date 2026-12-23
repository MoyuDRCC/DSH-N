#include "ui/views/plugins/cua_cast_window_internal.h"

namespace dsh::ui {

CuaLocalCastManager::CuaLocalCastManager(el::App* app) : impl_(std::make_shared<Impl>()) {
  impl_->app = app;
}

CuaLocalCastManager::~CuaLocalCastManager() {
  shutdown();
}

void CuaLocalCastManager::setApp(el::App* app) {
  impl_->app = app;
}

void CuaLocalCastManager::closeAll() {
  impl_->closeAllSlots();
}

void CuaLocalCastManager::shutdown() {
  // 先停止并等待采集线程退出，再关闭槽位并释放 WGC 硬件捕获流，最后解绑 el::App* 防止退出期悬空指针
  impl_->unbindAvoidService();
  impl_->shutdownWorker();
  impl_->closeAllSlots();
  impl_->app = nullptr;
}

}  // namespace dsh::ui
