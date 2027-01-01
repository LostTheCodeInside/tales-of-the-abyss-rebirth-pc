// nvcrash-1227: what this program hands vkCreateDevice about its queues stays valid until the process ends.
// RTSS (RTSSHooks64.dll, read on the PC) keeps a shallow copy of the VkDeviceCreateInfo and lists the queues of a device when it is made. A present
// on a queue that is not in a list with other entries makes a command pool of family -1, and the driver crashes inside our present call. So the
// texture network's device is made BEFORE the renderer's (EsrganNet::openDevice) and never again: whenever RTSS comes in, the renderer's
// queues are listed too, or nothing is.
#pragma once

#include <cstdint>
#include <vulkan/vulkan.h>

namespace toa::render
{
    struct VkQueueRequest
    {
        float priorities[2] = {};
        VkDeviceQueueCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};

        const VkDeviceQueueCreateInfo *set(uint32_t family, uint32_t count, float priority)
        {
            priorities[0] = priorities[1] = priority;
            info.queueFamilyIndex = family;
            info.queueCount = count;
            info.pQueuePriorities = priorities;
            return &info;
        }
    };
}
