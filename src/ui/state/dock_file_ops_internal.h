#pragma once

#include <string_view>

namespace dsh::ui {
namespace {

bool isSkippedScanDir(std::string_view name) noexcept {
  return name == ".git" || name == "node_modules" || name == "build" || name == "dist" ||
         name == "out" || name == ".venv" || name == "__pycache__" || name == "target" ||
         name == ".next" || name == ".turbo" || name == ".cache" || name == ".vs";
}

}  // namespace
}  // namespace dsh::ui
