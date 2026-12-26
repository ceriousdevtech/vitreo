// SPDX-License-Identifier: LGPL-2.1-only
// A null Vulkan ICD for vulkan_layer_probe on a Windows machine without a GPU
// driver (the winoracle VM). It exists only so the Khronos loader reaches its
// terminators: one physical device, one queue family with one queue, command
// pools and buffers, no extensions. Every dispatchable object starts with
// ICD_LOADER_MAGIC (vk_icd.h, LoaderDriverInterface.md "Driver Dispatchable
// Object Creation"). Never used under Vitreo, which is its own driver.
//
// Build: x86_64-w64-mingw32-gcc -O0 -shared -static -idirafter /opt/homebrew/include
//        -o vk_probe_null_icd64.dll vulkan_layer_probe_icd.c   (i686: add -Wl,--kill-at)
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __declspec(dllexport)

typedef struct { uintptr_t loader; int kind; } Obj;

static Obj* make(int kind) {
    Obj* o = (Obj*)calloc(1, 64);
    o->loader = ICD_LOADER_MAGIC;
    o->kind = kind;
    return o;
}

static Obj g_physical = {ICD_LOADER_MAGIC, 2};

static VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* a,
                                          VkInstance* out) {
    (void)info; (void)a;
    *out = (VkInstance)make(1);
    return VK_SUCCESS;
}
static void VKAPI_CALL DestroyInstance(VkInstance i, const VkAllocationCallbacks* a) { (void)a; free(i); }
static VkResult VKAPI_CALL EnumerateInstanceExtensionProperties(const char* layer, uint32_t* count,
                                                                VkExtensionProperties* p) {
    (void)p;
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    *count = 0;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL EnumeratePhysicalDevices(VkInstance i, uint32_t* count, VkPhysicalDevice* out) {
    (void)i;
    if (!out) { *count = 1; return VK_SUCCESS; }
    if (*count < 1) return VK_INCOMPLETE;
    g_physical.loader = ICD_LOADER_MAGIC;
    out[0] = (VkPhysicalDevice)&g_physical;
    *count = 1;
    return VK_SUCCESS;
}
static void VKAPI_CALL GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties* p) {
    (void)pd;
    memset(p, 0, sizeof(*p));
    p->apiVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
    strcpy(p->deviceName, "vitreo probe null device");
}
static void VKAPI_CALL GetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* f) {
    (void)pd;
    memset(f, 0, sizeof(*f));
}
static void VKAPI_CALL GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice pd, uint32_t* count,
                                                              VkQueueFamilyProperties* p) {
    (void)pd;
    if (!p) { *count = 1; return; }
    if (*count < 1) return;
    memset(p, 0, sizeof(*p));
    p->queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    p->queueCount = 1;
    *count = 1;
}
static void VKAPI_CALL GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* p) {
    (void)pd;
    memset(p, 0, sizeof(*p));
}
static void VKAPI_CALL GetPhysicalDeviceFormatProperties(VkPhysicalDevice pd, VkFormat f, VkFormatProperties* p) {
    (void)pd; (void)f;
    memset(p, 0, sizeof(*p));
}
static VkResult VKAPI_CALL GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice pd, VkFormat f, VkImageType t,
                                                                  VkImageTiling tl, VkImageUsageFlags u,
                                                                  VkImageCreateFlags c, VkImageFormatProperties* p) {
    (void)pd; (void)f; (void)t; (void)tl; (void)u; (void)c;
    memset(p, 0, sizeof(*p));
    return VK_ERROR_FORMAT_NOT_SUPPORTED;
}
static void VKAPI_CALL GetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice pd, VkFormat f, VkImageType t,
                                                                    VkSampleCountFlagBits s, VkImageUsageFlags u,
                                                                    VkImageTiling tl, uint32_t* count,
                                                                    VkSparseImageFormatProperties* p) {
    (void)pd; (void)f; (void)t; (void)s; (void)u; (void)tl; (void)p;
    *count = 0;
}
static VkResult VKAPI_CALL EnumerateDeviceLayerProperties(VkPhysicalDevice pd, uint32_t* count,
                                                          VkLayerProperties* p) {
    (void)pd; (void)p;
    *count = 0;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layer,
                                                              uint32_t* count, VkExtensionProperties* p) {
    (void)pd; (void)p;
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    *count = 0;
    return VK_SUCCESS;
}

typedef struct { Obj base; Obj* queue; } Device;

static VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* info,
                                        const VkAllocationCallbacks* a, VkDevice* out) {
    (void)pd; (void)info; (void)a;
    Device* d = (Device*)calloc(1, sizeof(Device));
    d->base.loader = ICD_LOADER_MAGIC;
    d->base.kind = 3;
    d->queue = make(4);
    *out = (VkDevice)d;
    return VK_SUCCESS;
}
static void VKAPI_CALL DestroyDevice(VkDevice d, const VkAllocationCallbacks* a) {
    (void)a;
    if (!d) return;
    free(((Device*)d)->queue);
    free(d);
}
static void VKAPI_CALL GetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue* out) {
    *out = (family == 0 && index == 0) ? (VkQueue)((Device*)d)->queue : VK_NULL_HANDLE;
}
static VkResult VKAPI_CALL DeviceWaitIdle(VkDevice d) { (void)d; return VK_SUCCESS; }
static VkResult VKAPI_CALL QueueWaitIdle(VkQueue q) { (void)q; return VK_SUCCESS; }
static VkResult VKAPI_CALL CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo* i,
                                             const VkAllocationCallbacks* a, VkCommandPool* out) {
    (void)d; (void)i; (void)a;
    *out = (VkCommandPool)(uintptr_t)make(5);
    return VK_SUCCESS;
}
static void VKAPI_CALL DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks* a) {
    (void)d; (void)a;
    free((void*)(uintptr_t)p);
}
static VkResult VKAPI_CALL AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo* i,
                                                  VkCommandBuffer* out) {
    (void)d;
    for (uint32_t k = 0; k < i->commandBufferCount; ++k) out[k] = (VkCommandBuffer)make(6);
    return VK_SUCCESS;
}
static void VKAPI_CALL FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer* b) {
    (void)d; (void)p;
    for (uint32_t k = 0; k < n; ++k) free(b[k]);
}

#define ENTRY(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)n
static PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice d, const char* name);
static PFN_vkVoidFunction lookup(const char* name) {
    ENTRY(CreateInstance); ENTRY(DestroyInstance); ENTRY(EnumerateInstanceExtensionProperties);
    ENTRY(EnumeratePhysicalDevices); ENTRY(GetPhysicalDeviceProperties); ENTRY(GetPhysicalDeviceFeatures);
    ENTRY(GetPhysicalDeviceQueueFamilyProperties); ENTRY(GetPhysicalDeviceMemoryProperties);
    ENTRY(EnumerateDeviceExtensionProperties); ENTRY(CreateDevice); ENTRY(GetPhysicalDeviceFormatProperties);
    ENTRY(GetPhysicalDeviceImageFormatProperties); ENTRY(GetPhysicalDeviceSparseImageFormatProperties);
    ENTRY(EnumerateDeviceLayerProperties); ENTRY(DestroyDevice);
    ENTRY(GetDeviceQueue); ENTRY(DeviceWaitIdle); ENTRY(QueueWaitIdle); ENTRY(CreateCommandPool);
    ENTRY(DestroyCommandPool); ENTRY(AllocateCommandBuffers); ENTRY(FreeCommandBuffers);
    ENTRY(GetDeviceProcAddr);
    return NULL;
}
static PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice d, const char* name) {
    (void)d;
    return lookup(name);
}

EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* version) {
    if (*version > 2) *version = 2;
    return VK_SUCCESS;
}
EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* name) {
    (void)instance;
    return lookup(name);
}
