// motion: motion vectors from the camera (Vibed\DXVK\README.md, step 3, first part). Each pixel's depth becomes a world
// point through this frame's view-projection and is projected with last frame's: the velocity is where that point was
// on screen last frame minus where it is now, in texture units (uv_prev - uv), in a G16R16F target the size of the
// screen. Plain D3D9 (shaders compiled at run time by d3dcompiler_47), so it runs on any renderer; what moves on its
// own (characters, effects) isn't in it yet: that needs each draw's previous world / joint matrices.
//
// Self-test (DMC4_DXVK_MV_TEST=1): every 30 frames it compares this frame with the last one, plain and warped by the
// velocity, on a 160 x 90 grid, and logs the two mean differences.
#pragma once
#include <d3d9.h>
#include <string>

namespace motion {

void set_log(void (*fn)(int level, const char* text));
void set_test(bool on);
// on_opaque: this frame's view-projection (the plugin API's view_proj rows)
void set_view_proj(const float vp[16]);
// on_present: builds the velocity target from the depth texture (and runs the self-test)
void update(IDirect3DDevice9* dev, IDirect3DTexture9* depth);
void reset();                           // before a device reset (default-pool targets)
IDirect3DTexture9* velocity();          // this frame's, or nullptr

} // namespace motion
