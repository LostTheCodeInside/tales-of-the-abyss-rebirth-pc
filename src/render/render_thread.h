// n4-5 (finding 011, plan Decision 1 A): the native renderer's device calls off the GS worker. wrapRenderThread puts a
// deferred Device in front of the real Vulkan or Direct3D 12 one: the GS worker's calls are recorded into a command
// stream (upload bytes copied in), and a render thread replays the stream on the real device, submits and presents.
// The GS worker waits only when the stream holds PS2X_NATIVE_RENDER_AHEAD fields (default 2), or at a call that needs
// the GPU's answer (readback, readBuffer, gsMemoryRead, a merged present with a read-back, attach/detach of the window,
// compute objects): those run on the calling thread on the real device once the render thread is idle.
// A failure on the render thread is sticky: the next renderer call returns false with the device's error. Presents
// return the last present's result. GSRenderer and both devices are unchanged. Behind PS2X_NATIVE_RENDER_THREAD=1.
#pragma once

#include "render_device.h"

#include <memory>

namespace toa::render
{
    std::unique_ptr<Device> wrapRenderThread(std::unique_ptr<Device> device);
}
