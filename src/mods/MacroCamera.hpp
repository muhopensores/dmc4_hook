#pragma once

#include "MacroHookActions.hpp"

class cCameraPlayer;
class uPlayer_old;

namespace macro_hook {
const char* apply_camera(Command cmd);
const char* arm_camera_reset(int direction, cCameraPlayer* camera, uPlayer_old* player);
bool camera_pending();
bool cancel_camera_reset();

namespace camera_detail {
int consume_reset(cCameraPlayer* camera, uPlayer_old* player);
} // namespace camera_detail
} // namespace macro_hook
