// WWE 2K14 test builds: a watchdog that ends a stuck run by itself and says what every guest thread was doing.
#pragma once

namespace rex::ui {
class Window;
class WindowedAppContext;
}  // namespace rex::ui

namespace wwe2k14::debug {

// Does nothing when wwe2k14_watch_exit_s, wwe2k14_watch_no_draw_exit_s and wwe2k14_watch_dump_s are all 0.
void StartWatch(rex::ui::WindowedAppContext& context, rex::ui::Window* window);

}  // namespace wwe2k14::debug
