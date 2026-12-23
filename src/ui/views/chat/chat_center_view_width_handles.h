#pragma once

#include "ui/views/chat/chat_center_view_internal.h"

namespace dsh::ui {

void renderChatCenterWidthHandles(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const std::shared_ptr<chat_center_detail::ChatVlHandle>& chat_vl,
                                   float pane_w,
                                   float content_w,
                                   float panel_end_inset);

}  // namespace dsh::ui
