/* EXPERIMENT (step 3c, 2026-12-05): RADV in EVO's title without WebKit.
 * Creates a device, fills a 1 MiB buffer on the GPU (RADV's compute fill
 * shader) three times and checks the bytes. Answers whether the in-title
 * RADV can run GPU work at all next to EVO's renderer and broker. */
#define VK_NO_PROTOTYPES
#include "../../../build/radv/include/vulkan/vulkan.h"

#include "evo_boot_log.h"

#include <stdint.h>
#include <string.h>

void *evo_wk_vkGetInstanceProcAddr(void *instance, const char *name);
void *evo_wk_vkGetDeviceProcAddr(void *device, const char *name);

#define IP(name) PFN_##name name = (PFN_##name)evo_wk_vkGetInstanceProcAddr(inst, #name)
#define DP(name) PFN_##name name = (PFN_##name)evo_wk_vkGetDeviceProcAddr(dev, #name)

void evo_radv_fill_test(void)
{
    VkInstance inst = VK_NULL_HANDLE;
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)evo_wk_vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "EVO", 1, "EVO", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r) {
        EVO_LOGE("gputest", "vkCreateInstance %d", r);
        return;
    }
    IP(vkEnumeratePhysicalDevices);
    IP(vkGetPhysicalDeviceQueueFamilyProperties);
    IP(vkGetPhysicalDeviceMemoryProperties);
    IP(vkCreateDevice);
    IP(vkDestroyInstance);
    VkPhysicalDevice pd;
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkQueueFamilyProperties qf[8];
    uint32_t nq = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t fam = 0;
    for (uint32_t i = 0; i < nq; i++)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            fam = i;
            break;
        }
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, fam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, 0, NULL, NULL};
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(pd, &dci, NULL, &dev);
    EVO_LOGI("gputest", "vkCreateDevice: %d (%u queue families, family %u)", r, nq, fam);
    if (r) {
        vkDestroyInstance(inst, NULL);
        return;
    }
    DP(vkGetDeviceQueue);
    DP(vkCreateBuffer);
    DP(vkGetBufferMemoryRequirements);
    DP(vkAllocateMemory);
    DP(vkBindBufferMemory);
    DP(vkMapMemory);
    DP(vkCreateCommandPool);
    DP(vkAllocateCommandBuffers);
    DP(vkBeginCommandBuffer);
    DP(vkCmdFillBuffer);
    DP(vkEndCommandBuffer);
    DP(vkCreateFence);
    DP(vkQueueSubmit);
    DP(vkWaitForFences);
    DP(vkResetFences);
    DP(vkResetCommandBuffer);
    DP(vkDeviceWaitIdle);
    DP(vkDestroyDevice);
    VkQueue q;
    vkGetDeviceQueue(dev, fam, 0, &q);
    const VkDeviceSize size = 1 << 20;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkBuffer buf;
    r = vkCreateBuffer(dev, &bci, NULL, &buf);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, type};
    VkDeviceMemory mem;
    r = vkAllocateMemory(dev, &mai, NULL, &mem);
    EVO_LOGI("gputest", "buffer %d, memory type %u: %d", 0, type, r);
    if (r) goto out;
    vkBindBufferMemory(dev, buf, mem, 0);
    uint32_t *words = NULL;
    vkMapMemory(dev, mem, 0, size, 0, (void **)&words);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, fam};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
    VkFence fence;
    vkCreateFence(dev, &fci, NULL, &fence);
    for (int round = 1; round <= 3; round++) {
        const uint32_t value = 0xA5A50000u | (uint32_t)round;
        memset(words, 0, size);
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                       VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
        vkBeginCommandBuffer(cb, &bi);
        vkCmdFillBuffer(cb, buf, 0, size, value);
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        vkResetFences(dev, 1, &fence);
        r = vkQueueSubmit(q, 1, &si, fence);
        const VkResult w = r ? r : vkWaitForFences(dev, 1, &fence, VK_TRUE, 3000000000ull);
        uint32_t bad = 0;
        for (uint32_t i = 0; i < size / 4; i++)
            if (words[i] != value) bad++;
        EVO_LOGI("gputest", "round %d: submit %d, wait %d, %u of %u words wrong (first 0x%08x)", round, r, w, bad,
                 (unsigned)(size / 4), words[0]);
        if (w) break;
    }
    vkDeviceWaitIdle(dev);
out:
    /* Everything is left as it is on purpose: an experiment, run once. */
    (void)vkDestroyDevice;
    (void)vkDestroyInstance;
}
