#pragma once

#include "ui/state/app_controller.h"

#include <string_view>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace dsh::ui {

// 查询系统初始深色模式首选项
inline bool queryInitialSystemDarkMode() {
  if (const el::Platform* plat = el::platformOrNull()) {
    return plat->systemPreferences().darkTheme;
  }
#ifdef _WIN32
  DWORD value = 0;
  DWORD size = sizeof(value);
  if (RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"AppsUseLightTheme",
                   RRF_RT_REG_DWORD,
                   nullptr,
                   &value,
                   &size) == ERROR_SUCCESS) {
    return value == 0;
  }
#endif
  return true;
}

}  // namespace dsh::ui
