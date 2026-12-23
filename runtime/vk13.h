/* Vulkan 1.3's functions, fetched from the device by name instead of linked: a system's Vulkan loader may be older than its driver
   (Ubuntu 20.04's is 1.2), and a program that links one of these doesn't even start there ("undefined symbol: vkCmdEndRendering").
   Include it after vulkan.h; the calls keep their usual names, in the toolkit and in a game's own code. One file per program defines
   the pointers (VK13_DEFINE before the include) and calls vk13_load once the device is made. A new 1.3 function goes on the list:
   tests/vk_names.py fails a program that links one. Our own code. */
#ifndef VK13_H
#define VK13_H
#include <vulkan/vulkan.h>
#define VK13_FNS(X) X(CmdBeginRendering) X(CmdEndRendering) X(CmdPipelineBarrier2) X(CmdSetCullMode) X(CmdSetDepthCompareOp) \
    X(CmdSetDepthTestEnable) X(CmdSetDepthWriteEnable) X(CmdSetStencilOp) X(CmdSetStencilTestEnable) \
    X(CmdWriteTimestamp2)
#define X(n) extern PFN_vk##n vk13_##n;
VK13_FNS(X)
#undef X
const char *vk13_load(VkDevice dev);        /* NULL, or the first function the driver lacks */
#define vkCmdBeginRendering      vk13_CmdBeginRendering
#define vkCmdEndRendering        vk13_CmdEndRendering
#define vkCmdPipelineBarrier2    vk13_CmdPipelineBarrier2
#define vkCmdSetCullMode         vk13_CmdSetCullMode
#define vkCmdSetDepthCompareOp   vk13_CmdSetDepthCompareOp
#define vkCmdSetDepthTestEnable  vk13_CmdSetDepthTestEnable
#define vkCmdSetDepthWriteEnable vk13_CmdSetDepthWriteEnable
#define vkCmdSetStencilOp        vk13_CmdSetStencilOp
#define vkCmdSetStencilTestEnable vk13_CmdSetStencilTestEnable
#define vkCmdWriteTimestamp2     vk13_CmdWriteTimestamp2
#endif
/* outside the guard: another header may have included this one before the file that defines them */
#if defined VK13_DEFINE && !defined VK13_DEFINED
#define VK13_DEFINED
#define X(n) PFN_vk##n vk13_##n;
VK13_FNS(X)
#undef X
const char *vk13_load(VkDevice dev) {
    const char *missing = NULL;
#define X(n) if (!(vk13_##n = (PFN_vk##n)vkGetDeviceProcAddr(dev, "vk" #n)) && !missing) missing = "vk" #n;
    VK13_FNS(X)
#undef X
    return missing;
}
#endif
