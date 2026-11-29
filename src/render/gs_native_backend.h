// The native renderer (finding 011) as the game's GS back end: PS2X_GS_RENDERER=native-vk, toa.ini [Display]
// Renderer=native-vk, or no Renderer key at all (the default since renderer-default-1128). main.cpp hands makeGsBackend
// to GSThreadedBackend::SetFactory and asks vulkanDeviceUsable() before it settles on native-vk.
#pragma once

#include "runtime/gs/gs_backend.h"

#include <memory>
#include <string>

namespace toa::render
{
    // The back end PS2X_GS_RENDERER asks for, or nullptr: not one of ours (or no GPU device), the runtime chooses.
    std::unique_ptr<GSRasterBackend> makeGsBackend();
    // True when a Vulkan device as makeGsBackend makes it can be made now (it is made and dropped); otherwise the reason.
    bool vulkanDeviceUsable(std::string &error);
}
