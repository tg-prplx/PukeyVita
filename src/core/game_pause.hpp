#pragma once
// R066: blurred backdrop cache state shared by Game::render and the GXM backend.
namespace pv::game::pauseBackdrop {
bool supported();
bool ready();
void setSupported(bool value);
void setReady(bool value);
// Per-frame request set by Game::render before gpu->render: 0 none, 1 capture, 2 reuse.
int frameMode();
void setFrameMode(int mode);
}
