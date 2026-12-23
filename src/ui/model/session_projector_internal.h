#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace dsh::ui {

std::string collapsePreviewUtf8(std::string_view src, size_t max_codepoints);
std::string stripWorkspacePrefixUtf8(std::string_view path, std::string_view ws_utf8);
std::wstring formatSubagentSettledTitle(std::string_view reason, bool en);
std::wstring formatTurnTriggerTitle(std::string_view k, bool en);

}  // namespace dsh::ui
