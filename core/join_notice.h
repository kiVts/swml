#pragma once
// Shows SWML's join refusal on the game's joining screen. Install after the native UI is available.
bool core_join_notice_install();
// Render thread, once a frame: drops the draw-time label watch when it is no longer needed.
void core_join_notice_tick();
