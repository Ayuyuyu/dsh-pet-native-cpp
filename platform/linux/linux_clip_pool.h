#pragma once

#include <string>

#include "core/clip_pool.h"

namespace linuxclips {

core::ClipInstance* Acquire(const std::string& name, const std::string& path,
                            bool loop, bool exclusive, int outW, int outH);
void Release(core::ClipInstance* inst);
void SetVisible(core::ClipInstance* inst, bool visible);
void UpdateAll();
void ResizeAll(int w, int h);
void StopAll();

unsigned int TextureOf(const core::ClipInstance* inst);
void SetGLWindow(unsigned long win);

}  // namespace linuxclips
