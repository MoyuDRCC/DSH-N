#include "ui/views/shell/shell_views.h"

#include "ui/views/schedules/schedule_manager_view.h"

namespace dsh::ui {

void renderSchedulesCenter(const std::shared_ptr<AppController>& ctrl,
                           el::State<double> last_drag_click) {
  renderScheduleManagerView(ctrl, last_drag_click);
}

}  // namespace dsh::ui
