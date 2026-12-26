// SPDX-License-Identifier: LGPL-2.1-only
// A Vulkan layer that records what the loader hands it, for
// vulkan_layer_probe.c. Built once per TAG (a, b, i, n, v1); every line it
// prints starts with "L<TAG> ". It intercepts the instance and device
// creation chains (LoaderLayerInterface.md "Layer Dispatch Initialization")
// and a few commands on each dispatchable object so the probe can see which
// calls pass through it, and reports:
//   - each VkLayer{Instance,Device}CreateInfo node the loader chains (sType,
//     function, link list length, which next-pointers are set),
//   - whether *pInstance was already set when vkCreateInstance reached it,
//   - the dispatch-key relations (VkPhysicalDevice vs VkInstance, VkQueue and
//     VkCommandBuffer vs VkDevice) and vkSet{Instance,Device}LoaderData,
//   - the pre-instance chains (VkEnumerateInstance*Chain headers).
// NO_NEGOTIATE builds an interface-version-1 layer that exports
// vkGetInstanceProcAddr / vkGetDeviceProcAddr instead of
// vkNegotiateLoaderLayerInterfaceVersion. WITH_DEP links a helper DLL that
// lives next to the layer (vulkan_layer_probe_dep.c).
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <vulkan/vk_icd.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef TAG
#define TAG "a"
#endif
#define EXPORT __declspec(dllexport)

#ifdef WITH_DEP
__declspec(dllimport) int vk_probe_dep_value(void);
#endif

static void out(const char* fmt, ...) {
    char buf[2048];
    int n = snprintf(buf, sizeof(buf), "L%s ", TAG);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - (size_t)n - 2, fmt, ap);
    va_end(ap);
    buf[n++] = '\n';
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, (DWORD)n, &written, NULL);
}

static void* key_of(const void* object) { return object ? *(void* const*)object : NULL; }

typedef struct {
    void* key;
    VkInstance instance;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkDestroyInstance destroy;
    PFN_vkEnumeratePhysicalDevices enumerate;
    PFN_vkGetPhysicalDeviceProperties properties;
} InstanceData;

typedef struct {
    void* key;
    VkDevice device;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyDevice destroy;
    PFN_vkGetDeviceQueue queue;
    PFN_vkDeviceWaitIdle wait;
    PFN_vkQueueWaitIdle queue_wait;
    PFN_vkAllocateCommandBuffers allocate;
} DeviceData;

static InstanceData g_instances[8];
static DeviceData g_devices[8];

static InstanceData* instance_data(const void* object) {
    void* key = key_of(object);
    for (int i = 0; i < 8; ++i) if (g_instances[i].key && g_instances[i].key == key) return &g_instances[i];
    return NULL;
}
static DeviceData* device_data(const void* object) {
    void* key = key_of(object);
    for (int i = 0; i < 8; ++i) if (g_devices[i].key && g_devices[i].key == key) return &g_devices[i];
    return NULL;
}

static void print_names(const char* what, uint32_t count, const char* const* names) {
    char line[1024] = "";
    for (uint32_t i = 0; i < count && names; ++i) {
        strncat(line, " ", sizeof(line) - strlen(line) - 1);
        strncat(line, names[i] ? names[i] : "(null)", sizeof(line) - strlen(line) - 1);
    }
    out("%s count=%u:%s", what, count, line);
}

static PFN_vkVoidFunction VKAPI_CALL layer_gipa(VkInstance instance, const char* name);
static PFN_vkVoidFunction VKAPI_CALL layer_gdpa(VkDevice device, const char* name);

static VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* a,
                                                VkInstance* pInstance) {
    out("CreateInstance prefilled=%d", *pInstance != NULL);
    print_names("ci layers", info->enabledLayerCount, info->ppEnabledLayerNames);
    print_names("ci exts", info->enabledExtensionCount, info->ppEnabledExtensionNames);
    if (info->pApplicationInfo) {
        out("ci app name=%s api=0x%x", info->pApplicationInfo->pApplicationName
                ? info->pApplicationInfo->pApplicationName : "(null)", info->pApplicationInfo->apiVersion);
    }
    VkLayerInstanceCreateInfo* link = NULL;
    PFN_vkSetInstanceLoaderData set_data = NULL;
    for (const VkBaseInStructure* node = info->pNext; node; node = node->pNext) {
        if (node->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) {
            out("ci node sType=%d", node->sType);
            continue;
        }
        VkLayerInstanceCreateInfo* ci = (VkLayerInstanceCreateInfo*)node;
        if (ci->function == VK_LAYER_LINK_INFO) {
            int links = 0;
            for (VkLayerInstanceLink* l = ci->u.pLayerInfo; l; l = l->pNext) ++links;
            out("ci node sType=%d function=%d links=%d gipa=%d gpdpa=%d", node->sType, ci->function, links,
                ci->u.pLayerInfo && ci->u.pLayerInfo->pfnNextGetInstanceProcAddr != NULL,
                ci->u.pLayerInfo && ci->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr != NULL);
            if (!link) link = ci;
        } else if (ci->function == VK_LOADER_DATA_CALLBACK) {
            out("ci node sType=%d function=%d set_data=%d", node->sType, ci->function,
                ci->u.pfnSetInstanceLoaderData != NULL);
            set_data = ci->u.pfnSetInstanceLoaderData;
        } else if (ci->function == VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK) {
            out("ci node sType=%d function=%d create=%d destroy=%d", node->sType, ci->function,
                ci->u.layerDevice.pfnLayerCreateDevice != NULL, ci->u.layerDevice.pfnLayerDestroyDevice != NULL);
        } else if (ci->function == VK_LOADER_FEATURES) {
            out("ci node sType=%d function=%d features=0x%x", node->sType, ci->function, ci->u.loaderFeatures);
        } else {
            out("ci node sType=%d function=%d", node->sType, ci->function);
        }
    }
    if (!link || !link->u.pLayerInfo) {
        out("CreateInstance no link info");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    PFN_vkGetInstanceProcAddr next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)next(NULL, "vkCreateInstance");
    out("ci next gipa(NULL,vkCreateInstance)=%d gipa(NULL,vkEnumerateInstanceExtensionProperties)=%d"
        " gipa(NULL,vkGetInstanceProcAddr)=%d gipa(NULL,vkDestroyInstance)=%d",
        create != NULL, next(NULL, "vkEnumerateInstanceExtensionProperties") != NULL,
        next(NULL, "vkGetInstanceProcAddr") != NULL, next(NULL, "vkDestroyInstance") != NULL);
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    void* before = *pInstance;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    VkResult r = create(info, a, pInstance);
    out("CreateInstance result=%d same_handle=%d", r, before == NULL || before == (void*)*pInstance);
    if (r != VK_SUCCESS) return r;
    InstanceData* d = NULL;
    for (int i = 0; i < 8 && !d; ++i) if (!g_instances[i].key) d = &g_instances[i];
    d->key = key_of(*pInstance);
    d->instance = *pInstance;
    d->gipa = next;
    d->destroy = (PFN_vkDestroyInstance)next(*pInstance, "vkDestroyInstance");
    d->enumerate = (PFN_vkEnumeratePhysicalDevices)next(*pInstance, "vkEnumeratePhysicalDevices");
    d->properties = (PFN_vkGetPhysicalDeviceProperties)next(*pInstance, "vkGetPhysicalDeviceProperties");
    out("ci next gipa(inst,vkCreateDevice)=%d gipa(inst,vkGetDeviceProcAddr)=%d gipa(inst,vkDestroyInstance)=%d"
        " gipa(inst,vkNoSuchFunction)=%d gipa(inst,vk_layerGetPhysicalDeviceProcAddr)=%d",
        next(*pInstance, "vkCreateDevice") != NULL, next(*pInstance, "vkGetDeviceProcAddr") != NULL,
        d->destroy != NULL, next(*pInstance, "vkNoSuchFunction") != NULL,
        next(*pInstance, "vk_layerGetPhysicalDeviceProcAddr") != NULL);
    if (set_data) {
        void* object[4] = {(void*)(uintptr_t)ICD_LOADER_MAGIC, 0, 0, 0};
        VkResult sr = set_data(*pInstance, object);
        out("set_instance_loader_data result=%d key_is_instance_key=%d", sr, object[0] == d->key);
    }
#ifdef WITH_DEP
    out("dep value=%d", vk_probe_dep_value());
#endif
    return VK_SUCCESS;
}

static void VKAPI_CALL layer_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* a) {
    InstanceData* d = instance_data(instance);
    out("DestroyInstance known=%d", d != NULL);
    if (!d) return;
    PFN_vkDestroyInstance destroy = d->destroy;
    memset(d, 0, sizeof(*d));
    if (destroy) destroy(instance, a);
}

static VkResult VKAPI_CALL layer_EnumeratePhysicalDevices(VkInstance instance, uint32_t* count,
                                                          VkPhysicalDevice* devices) {
    InstanceData* d = instance_data(instance);
    out("EnumeratePhysicalDevices known=%d", d != NULL);
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->enumerate(instance, count, devices);
    if (devices && r >= 0 && *count) out("EnumeratePhysicalDevices pd_key_is_instance_key=%d",
                                         key_of(devices[0]) == d->key);
    return r;
}

static void VKAPI_CALL layer_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties* p) {
    InstanceData* d = instance_data(pd);
    out("GetPhysicalDeviceProperties known=%d", d != NULL);
    if (d) d->properties(pd, p);
}

static VkResult VKAPI_CALL layer_CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* info,
                                              const VkAllocationCallbacks* a, VkDevice* pDevice) {
    InstanceData* inst = instance_data(pd);
    out("CreateDevice known_pd=%d prefilled=%d", inst != NULL, *pDevice != NULL);
    print_names("cd layers", info->enabledLayerCount, info->ppEnabledLayerNames);
    print_names("cd exts", info->enabledExtensionCount, info->ppEnabledExtensionNames);
    VkLayerDeviceCreateInfo* link = NULL;
    PFN_vkSetDeviceLoaderData set_data = NULL;
    for (const VkBaseInStructure* node = info->pNext; node; node = node->pNext) {
        if (node->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
            out("cd node sType=%d", node->sType);
            continue;
        }
        VkLayerDeviceCreateInfo* ci = (VkLayerDeviceCreateInfo*)node;
        if (ci->function == VK_LAYER_LINK_INFO) {
            int links = 0;
            for (VkLayerDeviceLink* l = ci->u.pLayerInfo; l; l = l->pNext) ++links;
            out("cd node sType=%d function=%d links=%d gipa=%d gdpa=%d", node->sType, ci->function, links,
                ci->u.pLayerInfo && ci->u.pLayerInfo->pfnNextGetInstanceProcAddr != NULL,
                ci->u.pLayerInfo && ci->u.pLayerInfo->pfnNextGetDeviceProcAddr != NULL);
            if (!link) link = ci;
        } else if (ci->function == VK_LOADER_DATA_CALLBACK) {
            out("cd node sType=%d function=%d set_data=%d", node->sType, ci->function,
                ci->u.pfnSetDeviceLoaderData != NULL);
            set_data = ci->u.pfnSetDeviceLoaderData;
        } else {
            out("cd node sType=%d function=%d", node->sType, ci->function);
        }
    }
    if (!link || !link->u.pLayerInfo || !inst) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)next_gipa(inst->instance, "vkCreateDevice");
    out("cd next gipa(inst,vkCreateDevice)=%d", create != NULL);
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    VkResult r = create(pd, info, a, pDevice);
    out("CreateDevice result=%d", r);
    if (r != VK_SUCCESS) return r;
    DeviceData* d = NULL;
    for (int i = 0; i < 8 && !d; ++i) if (!g_devices[i].key) d = &g_devices[i];
    d->key = key_of(*pDevice);
    d->device = *pDevice;
    d->gdpa = next_gdpa;
    d->destroy = (PFN_vkDestroyDevice)next_gdpa(*pDevice, "vkDestroyDevice");
    d->queue = (PFN_vkGetDeviceQueue)next_gdpa(*pDevice, "vkGetDeviceQueue");
    d->wait = (PFN_vkDeviceWaitIdle)next_gdpa(*pDevice, "vkDeviceWaitIdle");
    d->queue_wait = (PFN_vkQueueWaitIdle)next_gdpa(*pDevice, "vkQueueWaitIdle");
    d->allocate = (PFN_vkAllocateCommandBuffers)next_gdpa(*pDevice, "vkAllocateCommandBuffers");
    out("cd device_key_is_instance_key=%d next gdpa(dev,vkNoSuchFunction)=%d gdpa(dev,vkGetDeviceProcAddr)=%d",
        d->key == inst->key, next_gdpa(*pDevice, "vkNoSuchFunction") != NULL,
        next_gdpa(*pDevice, "vkGetDeviceProcAddr") != NULL);
    // The device chain ends in the driver's own vkGetDeviceProcAddr, so what
    // it answers for instance-level names is the driver's, not the loader's.
    out("cd icd next gdpa(dev,vkCreateDevice)=%d gdpa(dev,vkEnumeratePhysicalDevices)=%d",
        next_gdpa(*pDevice, "vkCreateDevice") != NULL, next_gdpa(*pDevice, "vkEnumeratePhysicalDevices") != NULL);
    if (set_data) {
        void* object[4] = {(void*)(uintptr_t)ICD_LOADER_MAGIC, 0, 0, 0};
        VkResult sr = set_data(*pDevice, object);
        out("set_device_loader_data result=%d key_is_device_key=%d", sr, object[0] == d->key);
    }
    return VK_SUCCESS;
}

static void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks* a) {
    DeviceData* d = device_data(device);
    out("DestroyDevice known=%d", d != NULL);
    if (!d) return;
    PFN_vkDestroyDevice destroy = d->destroy;
    memset(d, 0, sizeof(*d));
    if (destroy) destroy(device, a);
}

static void VKAPI_CALL layer_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* q) {
    DeviceData* d = device_data(device);
    out("GetDeviceQueue known=%d", d != NULL);
    if (!d) return;
    d->queue(device, family, index, q);
    out("GetDeviceQueue queue_key_is_device_key=%d", *q && key_of(*q) == d->key);
}

static VkResult VKAPI_CALL layer_DeviceWaitIdle(VkDevice device) {
    DeviceData* d = device_data(device);
    out("DeviceWaitIdle known=%d", d != NULL);
    return d ? d->wait(device) : VK_ERROR_DEVICE_LOST;
}

static VkResult VKAPI_CALL layer_QueueWaitIdle(VkQueue queue) {
    DeviceData* d = device_data(queue);
    out("QueueWaitIdle known=%d", d != NULL);
    return d ? d->queue_wait(queue) : VK_ERROR_DEVICE_LOST;
}

static VkResult VKAPI_CALL layer_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info,
                                                        VkCommandBuffer* buffers) {
    DeviceData* d = device_data(device);
    out("AllocateCommandBuffers known=%d", d != NULL);
    if (!d) return VK_ERROR_DEVICE_LOST;
    VkResult r = d->allocate(device, info, buffers);
    if (r == VK_SUCCESS) out("AllocateCommandBuffers buffer_key_is_device_key=%d", key_of(buffers[0]) == d->key);
    return r;
}

#define INTERCEPT(n) if (!strcmp(name, "vk" #n)) return (PFN_vkVoidFunction)layer_##n
static PFN_vkVoidFunction device_intercept(const char* name) {
    INTERCEPT(DestroyDevice); INTERCEPT(GetDeviceQueue); INTERCEPT(DeviceWaitIdle); INTERCEPT(QueueWaitIdle);
    INTERCEPT(AllocateCommandBuffers);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)layer_gdpa;
    return NULL;
}
static PFN_vkVoidFunction instance_intercept(const char* name) {
    INTERCEPT(CreateInstance); INTERCEPT(DestroyInstance); INTERCEPT(EnumeratePhysicalDevices);
    INTERCEPT(GetPhysicalDeviceProperties); INTERCEPT(CreateDevice);
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)layer_gipa;
    return device_intercept(name);
}

static PFN_vkVoidFunction VKAPI_CALL layer_gipa(VkInstance instance, const char* name) {
    PFN_vkVoidFunction own = instance_intercept(name);
    if (own) return own;
    InstanceData* d = instance_data(instance);
    return d ? d->gipa(instance, name) : NULL;
}

static PFN_vkVoidFunction VKAPI_CALL layer_gdpa(VkDevice device, const char* name) {
    PFN_vkVoidFunction own = device_intercept(name);
    if (own) return own;
    DeviceData* d = device_data(device);
    return d ? d->gdpa(device, name) : NULL;
}

/// The probe compares procedure addresses the loader returns with these.
EXPORT PFN_vkVoidFunction probe_intercept(const char* name) { return instance_intercept(name); }

#ifdef NO_NEGOTIATE
EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    return layer_gipa(instance, name);
}
EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name) {
    return layer_gdpa(device, name);
}
#else
EXPORT VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    out("Negotiate sType=%d pNext=%d version=%u", v->sType, v->pNext != NULL, v->loaderLayerInterfaceVersion);
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = layer_gipa;
    v->pfnGetDeviceProcAddr = layer_gdpa;
    v->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
#endif

// Pre-instance intercepts (manifest "pre_instance_functions", implicit only).
EXPORT VkResult VKAPI_CALL probe_pre_extensions(const VkEnumerateInstanceExtensionPropertiesChain* chain,
                                                const char* layer, uint32_t* count, VkExtensionProperties* p) {
    out("pre EnumerateInstanceExtensionProperties type=%d version=%u size=%u next_link=%d layer=%s",
        chain->header.type, chain->header.version, chain->header.size, chain->pNextLink != NULL,
        layer ? layer : "(null)");
    return chain->pfnNextLayer(chain->pNextLink, layer, count, p);
}
EXPORT VkResult VKAPI_CALL probe_pre_layers(const VkEnumerateInstanceLayerPropertiesChain* chain, uint32_t* count,
                                            VkLayerProperties* p) {
    out("pre EnumerateInstanceLayerProperties type=%d version=%u size=%u next_link=%d", chain->header.type,
        chain->header.version, chain->header.size, chain->pNextLink != NULL);
    return chain->pfnNextLayer(chain->pNextLink, count, p);
}
EXPORT VkResult VKAPI_CALL probe_pre_version(const VkEnumerateInstanceVersionChain* chain, uint32_t* version) {
    out("pre EnumerateInstanceVersion type=%d version=%u size=%u next_link=%d", chain->header.type,
        chain->header.version, chain->header.size, chain->pNextLink != NULL);
    return chain->pfnNextLayer(chain->pNextLink, version);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r) {
    (void)h; (void)r;
    if (reason == DLL_PROCESS_ATTACH) out("attach");
    if (reason == DLL_PROCESS_DETACH) out("detach");
    return TRUE;
}
