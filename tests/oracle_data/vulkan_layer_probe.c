// SPDX-License-Identifier: LGPL-2.1-only
// vulkan_layer_probe: what the Windows Vulkan loader (vulkan-1.dll) does with
// layers, measured from an application and from inside test layers
// (vulkan_layer_probe_layer.c, built per tag a, b, i, n, v1).
//
// The probe writes its own layer manifests next to itself and points the
// loader at them with VK_LAYER_PATH / VK_IMPLICIT_LAYER_PATH (both ignored
// when the process is elevated, so an elevated run relaunches itself with a
// filtered medium-integrity token). It then records: enumeration of layers
// and of each layer's extensions (manifest-only facts: api_version and
// implementation_version parsing, malformed/incomplete manifests, a layer
// whose library is missing, duplicates, meta layers, implicit-layer
// enable/disable environment rules), vkCreateInstance / vkCreateDevice
// results for unknown layers and layer-provided extensions, the chain order
// (implicit, VK_INSTANCE_LAYERS / VK_LOADER_LAYERS_ENABLE, application), and
// which procedure addresses vkGet{Instance,Device}ProcAddr hand back.
// Only facts about the probe's own layers are printed: other layers
// installed on the machine (Steam, OBS, ...) are filtered out.
//
// Layout next to the executable (built by the check script / by hand):
//   layers<bits>\vk_probe_layer_{a,b,i,n,v1}.dll, layers<bits>\vk_probe_dep.dll
//   vk_probe_null_icd<bits>.dll (Windows without a GPU driver only)
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <sddl.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN64)
#define BITS "64"
#else
#define BITS "32"
#endif

static HMODULE g_vk;
static char g_dir[MAX_PATH];
static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkEnumerateInstanceLayerProperties enum_layers;
static PFN_vkEnumerateInstanceExtensionProperties enum_exts;
static PFN_vkCreateInstance create_instance;

static void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static FARPROC exp_(const char* name) { return GetProcAddress(g_vk, name); }

static int relaunch_if_elevated(void) {
    if (GetEnvironmentVariableA("VKPROBE_CHILD", NULL, 0)) return -1;
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token)) return -1;
    BYTE buf[256];
    DWORD len = 0;
    if (!GetTokenInformation(token, TokenIntegrityLevel, buf, sizeof(buf), &len)) return -1;
    TOKEN_MANDATORY_LABEL* label = (TOKEN_MANDATORY_LABEL*)buf;
    DWORD rid = *GetSidSubAuthority(label->Label.Sid, *GetSidSubAuthorityCount(label->Label.Sid) - 1);
    if (rid < SECURITY_MANDATORY_HIGH_RID) return -1;
    HANDLE restricted;
    if (!CreateRestrictedToken(token, LUA_TOKEN | DISABLE_MAX_PRIVILEGE, 0, NULL, 0, NULL, 0, NULL, &restricted)) {
        say("relaunch CreateRestrictedToken failed %lu", GetLastError());
        return 2;
    }
    PSID medium;
    ConvertStringSidToSidA("S-1-16-8192", &medium);
    TOKEN_MANDATORY_LABEL tml = {{medium, SE_GROUP_INTEGRITY}};
    if (!SetTokenInformation(restricted, TokenIntegrityLevel, &tml, sizeof(tml) + GetLengthSid(medium))) {
        say("relaunch SetTokenInformation failed %lu", GetLastError());
        return 2;
    }
    SetEnvironmentVariableA("VKPROBE_CHILD", "1");
    STARTUPINFOA si = {sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi;
    if (!CreateProcessAsUserA(restricted, NULL, GetCommandLineA(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        say("relaunch CreateProcessAsUser failed %lu", GetLastError());
        return 2;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    return (int)code;
}

static void write_file(const char* sub, const char* name, const char* text) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\vkprobe%s\\%s\\%s", g_dir, BITS, sub, name);
    FILE* f = fopen(path, "wb");
    if (!f) { say("cannot write %s", path); exit(3); }
    fputs(text, f);
    fclose(f);
}

static void layer_manifest(const char* sub, const char* file, const char* version, const char* body) {
    char text[4096];
    snprintf(text, sizeof(text), "{\n  \"file_format_version\": \"%s\",\n  %s\n}\n", version, body);
    write_file(sub, file, text);
}

#define LIB(tag) "\"library_path\": \"..\\\\..\\\\layers" BITS "\\\\vk_probe_layer_" tag ".dll\""

static void write_manifests(void) {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\vkprobe%s", g_dir, BITS);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof(path), "%s\\vkprobe%s\\explicit", g_dir, BITS);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof(path), "%s\\vkprobe%s\\implicit", g_dir, BITS);
    CreateDirectoryA(path, NULL);
    layer_manifest("explicit", "probe_a.json", "1.1.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_a\", \"type\": \"INSTANCE\", " LIB("a") ", "
        "\"api_version\": \"1.3.5\", \"implementation_version\": \"7\", \"description\": \"probe layer A\", "
        "\"instance_extensions\": [{\"name\": \"VK_EXT_validation_features\", \"spec_version\": \"6\"}, "
        "{\"name\": \"VK_VITREO_probe_instance_a\", \"spec_version\": \"12\"}], "
        "\"device_extensions\": [{\"name\": \"VK_VITREO_probe_device_a\", \"spec_version\": \"2\", "
        "\"entrypoints\": [\"vkProbeA\"]}]}");
    layer_manifest("explicit", "probe_b.json", "1.0.1",
        "\"layers\": [{\"name\": \"VK_LAYER_VITREO_probe_b\", \"type\": \"GLOBAL\", " LIB("b") ", "
        "\"api_version\": \"1.2.0\", \"implementation_version\": \"1\", \"description\": \"probe layer B\"}, "
        "{\"name\": \"VK_LAYER_VITREO_probe_missing\", \"type\": \"INSTANCE\", "
        "\"library_path\": \"no_such_layer_library.dll\", \"api_version\": \"1.0.0\", "
        "\"implementation_version\": \"1\", \"description\": \"library is missing\"}]");
    write_file("explicit", "probe_bad.json", "{ \"file_format_version\": \"1.0.0\", \"layer\": { not json");
    layer_manifest("explicit", "probe_c_noapi.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_noapi\", \"type\": \"INSTANCE\", " LIB("b") ", "
        "\"implementation_version\": \"1\", \"description\": \"no api_version\"}");
    layer_manifest("explicit", "probe_d_devtype.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_devtype\", \"type\": \"DEVICE\", " LIB("b") ", "
        "\"api_version\": \"1.0.0\", \"implementation_version\": \"1\", \"description\": \"DEVICE type\"}");
    layer_manifest("explicit", "probe_dup.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_b\", \"type\": \"INSTANCE\", " LIB("v1") ", "
        "\"api_version\": \"1.0.0\", \"implementation_version\": \"99\", \"description\": \"duplicate B\"}");
    layer_manifest("explicit", "probe_e_bigver.json", "2.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_bigver\", \"type\": \"INSTANCE\", " LIB("b") ", "
        "\"api_version\": \"1.0.0\", \"implementation_version\": \"1\", \"description\": \"format 2.0.0\"}");
    layer_manifest("explicit", "probe_f_nodesc.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_nodesc\", \"type\": \"INSTANCE\", " LIB("b") ", "
        "\"api_version\": \"1.0.0\", \"implementation_version\": \"1\"}");
    layer_manifest("explicit", "probe_g_noimpl.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_noimpl\", \"type\": \"INSTANCE\", " LIB("b") ", "
        "\"api_version\": \"1.0.0\", \"description\": \"no implementation_version\"}");
    layer_manifest("explicit", "probe_meta.json", "1.1.1",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_meta\", \"type\": \"GLOBAL\", "
        "\"api_version\": \"1.2.0\", \"implementation_version\": \"1\", \"description\": \"meta B then A\", "
        "\"component_layers\": [\"VK_LAYER_VITREO_probe_b\", \"VK_LAYER_VITREO_probe_a\"]}");
    layer_manifest("explicit", "probe_v1.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_v1\", \"type\": \"INSTANCE\", " LIB("v1") ", "
        "\"api_version\": \"1.0.0\", \"implementation_version\": \"1\", \"description\": \"interface 1\"}");
    layer_manifest("implicit", "probe_i.json", "1.1.2",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_i\", \"type\": \"GLOBAL\", " LIB("i") ", "
        "\"api_version\": \"1.1.0\", \"implementation_version\": \"3\", \"description\": \"implicit I\", "
        "\"instance_extensions\": [{\"name\": \"VK_EXT_validation_flags\", \"spec_version\": \"2\"}, "
        "{\"name\": \"VK_VITREO_probe_implicit\", \"spec_version\": \"1\"}], "
        "\"enable_environment\": {\"VITREO_PROBE_I_ENABLE\": \"1\"}, "
        "\"disable_environment\": {\"VITREO_PROBE_I_DISABLE\": \"1\"}, "
        "\"pre_instance_functions\": {\"vkEnumerateInstanceExtensionProperties\": \"probe_pre_extensions\", "
        "\"vkEnumerateInstanceLayerProperties\": \"probe_pre_layers\", "
        "\"vkEnumerateInstanceVersion\": \"probe_pre_version\"}}");
    layer_manifest("implicit", "probe_n.json", "1.0.0",
        "\"layer\": {\"name\": \"VK_LAYER_VITREO_probe_n\", \"type\": \"GLOBAL\", " LIB("n") ", "
        "\"api_version\": \"1.0.0\", \"implementation_version\": \"1\", \"description\": \"implicit, no disable\"}");
}

static int is_probe(const char* name) { return strncmp(name, "VK_LAYER_VITREO_probe", 21) == 0; }

static void print_layers(const char* label) {
    uint32_t n = 0;
    VkResult r = enum_layers(&n, NULL);
    VkLayerProperties* p = (VkLayerProperties*)calloc(n + 1, sizeof(*p));
    uint32_t got = n;
    VkResult r2 = enum_layers(&got, p);
    int k = 0;
    for (uint32_t i = 0; i < got; ++i) if (is_probe(p[i].layerName)) {
        say("%s layer[%d] %s spec=%u.%u.%u impl=%u desc=\"%s\"", label, k++, p[i].layerName,
            VK_API_VERSION_MAJOR(p[i].specVersion), VK_API_VERSION_MINOR(p[i].specVersion),
            VK_API_VERSION_PATCH(p[i].specVersion), p[i].implementationVersion, p[i].description);
    }
    say("%s results=%d,%d probe_layers=%d", label, r, r2, k);
    if (n) {
        uint32_t small = 0;
        say("%s capacity0 result=%d count=%u", label, enum_layers(&small, p), small);
    }
    free(p);
}

static void print_exts(const char* label, const char* layer) {
    uint32_t n = 77;
    VkResult r = enum_exts(layer, &n, NULL);
    char line[1024] = "";
    VkExtensionProperties p[16];
    uint32_t got = 16;
    VkResult r2 = r == VK_SUCCESS ? enum_exts(layer, &got, p) : r;
    if (r == VK_SUCCESS) {
        for (uint32_t i = 0; i < got; ++i) {
            char item[300];
            snprintf(item, sizeof(item), " %s:%u", p[i].extensionName, p[i].specVersion);
            strncat(line, item, sizeof(line) - strlen(line) - 1);
        }
    }
    say("%s exts(%s) result=%d,%d count=%u:%s", label, layer ? layer : "NULL", r, r2,
        r == VK_SUCCESS ? n : 77u, line);
    if (r == VK_SUCCESS && n) {
        uint32_t zero = 0;
        VkResult r3 = enum_exts(layer, &zero, p);
        say("%s exts(%s) capacity0 result=%d count=%u", label, layer ? layer : "NULL", r3, zero);
    }
}

static int global_has(const char* ext) {
    uint32_t n = 0;
    enum_exts(NULL, &n, NULL);
    VkExtensionProperties* p = (VkExtensionProperties*)calloc(n + 1, sizeof(*p));
    enum_exts(NULL, &n, p);
    int found = 0;
    for (uint32_t i = 0; i < n; ++i) if (!strcmp(p[i].extensionName, ext)) found = 1;
    free(p);
    return found;
}

static VkResult make_instance(const char* label, int nl, const char** layers, int ne, const char** exts,
                              VkInstance* out) {
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vkprobe", 1, "none", 1,
                             VK_MAKE_API_VERSION(0, 1, 1, 0)};
    // An application structure in the chain (no layer or driver here uses
    // it): where the loader puts its own nodes relative to it.
    VkValidationFlagsEXT flags = {VK_STRUCTURE_TYPE_VALIDATION_FLAGS_EXT, NULL, 0, NULL};
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &flags, 0, &app, (uint32_t)nl, layers,
                               (uint32_t)ne, exts};
    say("== %s", label);
    *out = VK_NULL_HANDLE;
    VkResult r = create_instance(&ci, NULL, out);
    say("%s create result=%d", label, r);
    return r;
}

static void destroy_instance(VkInstance inst) {
    PFN_vkDestroyInstance d = (PFN_vkDestroyInstance)exp_("vkDestroyInstance");
    if (inst) d(inst, NULL);
}

static void* key_of(const void* object) { return object ? *(void* const*)object : NULL; }

static FARPROC layer_fn(const char* tag, const char* name) {
    char path[64];
    snprintf(path, sizeof(path), "vk_probe_layer_%s.dll", tag);
    HMODULE h = GetModuleHandleA(path);
    if (!h) return NULL;
    PFN_vkVoidFunction (*intercept)(const char*) = (PFN_vkVoidFunction(*)(const char*))GetProcAddress(h,
                                                                                         "probe_intercept");
    return intercept ? (FARPROC)intercept(name) : NULL;
}

static const char* which(FARPROC f, const char* name) {
    if (!f) return "null";
    if (f == exp_(name)) return "export";
    if (f == layer_fn("i", name)) return "layer_i";
    if (f == layer_fn("a", name)) return "layer_a";
    if (f == layer_fn("b", name)) return "layer_b";
    return "other";
}

static void device_flow(VkInstance inst) {
    PFN_vkEnumeratePhysicalDevices enum_pd = (PFN_vkEnumeratePhysicalDevices)exp_("vkEnumeratePhysicalDevices");
    uint32_t n = 0;
    VkResult r = enum_pd(inst, &n, NULL);
    VkPhysicalDevice pds[4];
    n = 1;
    VkResult r2 = enum_pd(inst, &n, pds);
    say("app EnumeratePhysicalDevices result=%d,%d count=%u", r, r2, n);
    if (r2 < 0 || n == 0) return;
    VkPhysicalDevice pd = pds[0];
    say("app pd_key_is_instance_key=%d", key_of(pd) == key_of(inst));
    VkPhysicalDeviceProperties props;
    ((PFN_vkGetPhysicalDeviceProperties)exp_("vkGetPhysicalDeviceProperties"))(pd, &props);
    FARPROC gp = (FARPROC)gipa(inst, "vkGetPhysicalDeviceProperties");
    say("app gipa(inst,vkGetPhysicalDeviceProperties)=%s", which(gp, "vkGetPhysicalDeviceProperties"));
    ((PFN_vkGetPhysicalDeviceProperties)gp)(pd, &props);

    PFN_vkEnumerateDeviceLayerProperties dl = (PFN_vkEnumerateDeviceLayerProperties)exp_(
        "vkEnumerateDeviceLayerProperties");
    uint32_t dn = 0;
    VkResult dr = dl(pd, &dn, NULL);
    VkLayerProperties lp[16];
    uint32_t dgot = 16;
    dl(pd, &dgot, lp);
    char line[1024] = "";
    for (uint32_t i = 0; i < dgot; ++i) if (is_probe(lp[i].layerName)) {
        strncat(line, " ", sizeof(line) - strlen(line) - 1);
        strncat(line, lp[i].layerName, sizeof(line) - strlen(line) - 1);
    }
    say("app EnumerateDeviceLayerProperties result=%d probe:%s", dr, line);

    PFN_vkEnumerateDeviceExtensionProperties de = (PFN_vkEnumerateDeviceExtensionProperties)exp_(
        "vkEnumerateDeviceExtensionProperties");
    const char* names[] = {"VK_LAYER_VITREO_probe_a", "VK_LAYER_VITREO_probe_b", "VK_LAYER_VITREO_probe_i",
                           "VK_LAYER_VITREO_probe_unknown", "VK_LAYER_VITREO_probe_missing",
                           "VK_LAYER_VITREO_probe_v1"};
    for (int i = 0; i < 6; ++i) {
        uint32_t c = 77;
        VkResult er = de(pd, names[i], &c, NULL);
        VkExtensionProperties ep[8];
        uint32_t cg = 8;
        char el[512] = "";
        if (er == VK_SUCCESS && de(pd, names[i], &cg, ep) == VK_SUCCESS) {
            for (uint32_t k = 0; k < cg; ++k) {
                char item[300];
                snprintf(item, sizeof(item), " %s:%u", ep[k].extensionName, ep[k].specVersion);
                strncat(el, item, sizeof(el) - strlen(el) - 1);
            }
        }
        say("app device exts(%s) result=%d count=%u:%s", names[i], er, er == VK_SUCCESS ? c : 77u, el);
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &priority};
    PFN_vkCreateDevice cd = (PFN_vkCreateDevice)exp_("vkCreateDevice");
    PFN_vkDestroyDevice dd = (PFN_vkDestroyDevice)exp_("vkDestroyDevice");
    const char* bad_ext[] = {"VK_VITREO_probe_device_b"};
    VkDeviceCreateInfo ci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &q, 0, NULL, 1, bad_ext, NULL};
    VkDevice dev = VK_NULL_HANDLE;
    say("app CreateDevice(unprovided ext) result=%d", cd(pd, &ci, NULL, &dev));
    const char* dev_layers[] = {"VK_LAYER_VITREO_probe_unknown"};
    ci.enabledExtensionCount = 0;
    ci.enabledLayerCount = 1;
    ci.ppEnabledLayerNames = dev_layers;
    dev = VK_NULL_HANDLE;
    VkResult lr = cd(pd, &ci, NULL, &dev);
    say("app CreateDevice(unknown device layer) result=%d", lr);
    if (lr == VK_SUCCESS) dd(dev, NULL);
    const char* good_ext[] = {"VK_VITREO_probe_device_a"};
    ci.enabledLayerCount = 0;
    ci.ppEnabledLayerNames = NULL;
    ci.enabledExtensionCount = 1;
    ci.ppEnabledExtensionNames = good_ext;
    dev = VK_NULL_HANDLE;
    VkResult cr = cd(pd, &ci, NULL, &dev);
    say("app CreateDevice(layer ext) result=%d", cr);
    if (cr != VK_SUCCESS) return;
    say("app device_key_is_instance_key=%d", key_of(dev) == key_of(inst));
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)exp_("vkGetDeviceProcAddr");
    say("app gdpa(dev,vkDeviceWaitIdle)=%s gipa(inst,vkDeviceWaitIdle)=%s gdpa(dev,vkGetDeviceProcAddr)=%s"
        " gdpa(dev,vkQueueWaitIdle)=%s gdpa(dev,vkCreateCommandPool)=%s",
        which((FARPROC)gdpa(dev, "vkDeviceWaitIdle"), "vkDeviceWaitIdle"),
        which((FARPROC)gipa(inst, "vkDeviceWaitIdle"), "vkDeviceWaitIdle"),
        which((FARPROC)gdpa(dev, "vkGetDeviceProcAddr"), "vkGetDeviceProcAddr"),
        which((FARPROC)gdpa(dev, "vkQueueWaitIdle"), "vkQueueWaitIdle"),
        which((FARPROC)gdpa(dev, "vkCreateCommandPool"), "vkCreateCommandPool") );
    say("app gipa(inst,vkCreateDevice)=%s gipa(inst,vkGetInstanceProcAddr)=%s gipa(inst,vkDestroyInstance)=%s"
        " gipa(inst,vkProbeA)=%d gdpa(dev,vkProbeA)=%d gipa(NULL,vkCreateInstance)=%s",
        which((FARPROC)gipa(inst, "vkCreateDevice"), "vkCreateDevice"),
        which((FARPROC)gipa(inst, "vkGetInstanceProcAddr"), "vkGetInstanceProcAddr"),
        which((FARPROC)gipa(inst, "vkDestroyInstance"), "vkDestroyInstance"),
        gipa(inst, "vkProbeA") != NULL, gdpa(dev, "vkProbeA") != NULL,
        which((FARPROC)gipa(NULL, "vkCreateInstance"), "vkCreateInstance"));
    // The device chain ends in the driver's vkGetDeviceProcAddr.
    say("app icd gdpa(dev,vkGetPhysicalDeviceProperties)=%d", gdpa(dev, "vkGetPhysicalDeviceProperties") != NULL);
    // The commands that create dispatchable objects: does vkGetDeviceProcAddr
    // hand out the loader's trampoline (which sets the new object's key)?
    say("app gdpa(dev,vkGetDeviceQueue)=%s gdpa(dev,vkGetDeviceQueue2)=%s gdpa(dev,vkAllocateCommandBuffers)=%s"
        " gdpa(dev,vkDestroyDevice)=%s gipa(inst,vkGetDeviceQueue)=%s gipa(inst,vkAllocateCommandBuffers)=%s",
        which((FARPROC)gdpa(dev, "vkGetDeviceQueue"), "vkGetDeviceQueue"),
        which((FARPROC)gdpa(dev, "vkGetDeviceQueue2"), "vkGetDeviceQueue2"),
        which((FARPROC)gdpa(dev, "vkAllocateCommandBuffers"), "vkAllocateCommandBuffers"),
        which((FARPROC)gdpa(dev, "vkDestroyDevice"), "vkDestroyDevice"),
        which((FARPROC)gipa(inst, "vkGetDeviceQueue"), "vkGetDeviceQueue"),
        which((FARPROC)gipa(inst, "vkAllocateCommandBuffers"), "vkAllocateCommandBuffers"));
    {
        // A queue fetched through the vkGetDeviceProcAddr pointer.
        VkQueue gq = VK_NULL_HANDLE;
        ((PFN_vkGetDeviceQueue)gdpa(dev, "vkGetDeviceQueue"))(dev, 0, 0, &gq);
        say("app gdpa-queue_key_is_device_key=%d", gq && key_of(gq) == key_of(dev));
    }
    VkQueue queue = VK_NULL_HANDLE;
    ((PFN_vkGetDeviceQueue)exp_("vkGetDeviceQueue"))(dev, 0, 0, &queue);
    say("app queue_key_is_device_key=%d", queue && key_of(queue) == key_of(dev));
    say("app DeviceWaitIdle(export) result=%d", ((PFN_vkDeviceWaitIdle)exp_("vkDeviceWaitIdle"))(dev));
    say("app DeviceWaitIdle(gdpa) result=%d", ((PFN_vkDeviceWaitIdle)gdpa(dev, "vkDeviceWaitIdle"))(dev));
    say("app QueueWaitIdle(export) result=%d", ((PFN_vkQueueWaitIdle)exp_("vkQueueWaitIdle"))(queue));
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkResult pr = ((PFN_vkCreateCommandPool)exp_("vkCreateCommandPool"))(dev, &pi, NULL, &pool);
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkResult ar = ((PFN_vkAllocateCommandBuffers)exp_("vkAllocateCommandBuffers"))(dev, &ai, &cb);
    say("app CreateCommandPool result=%d AllocateCommandBuffers result=%d buffer_key_is_device_key=%d", pr, ar,
        cb && key_of(cb) == key_of(dev));
    if (cb) ((PFN_vkFreeCommandBuffers)exp_("vkFreeCommandBuffers"))(dev, pool, 1, &cb);
    if (pool) ((PFN_vkDestroyCommandPool)exp_("vkDestroyCommandPool"))(dev, pool, NULL);
    dd(dev, NULL);
    say("app device destroyed");
}

static void set_env(const char* name, const char* value) {
    SetEnvironmentVariableA(name, value);
    say("env %s=%s", name, value ? value : "(unset)");
}

int main(void) {
    GetModuleFileNameA(NULL, g_dir, sizeof(g_dir));
    *strrchr(g_dir, '\\') = 0;
    char value[MAX_PATH * 2];
    snprintf(value, sizeof(value), "%s\\vk_probe_null_icd%s.json", g_dir, BITS);
    if (!GetEnvironmentVariableA("VKPROBE_CHILD", NULL, 0)) {
        // Written before an elevated run relaunches itself: the filtered
        // child may not write here.
        write_manifests();
        char icd[MAX_PATH * 2];
        snprintf(icd, sizeof(icd), "{\"file_format_version\": \"1.0.0\", \"ICD\": {\"library_path\": "
                 "\".\\\\vk_probe_null_icd%s.dll\", \"api_version\": \"1.0.0\"}}", BITS);
        FILE* f = fopen(value, "wb");
        if (f) { fputs(icd, f); fclose(f); }
    }
    int code = relaunch_if_elevated();
    if (code >= 0) return code;
    if (getenv("VKPROBE_DIAG")) {
        HANDLE token;
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token);
        BYTE buf[256];
        DWORD len = 0;
        GetTokenInformation(token, TokenIntegrityLevel, buf, sizeof(buf), &len);
        TOKEN_MANDATORY_LABEL* label = (TOKEN_MANDATORY_LABEL*)buf;
        TOKEN_ELEVATION elevation = {0};
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &len);
        say("diag il=0x%lx elevated=%lu", *GetSidSubAuthority(label->Label.Sid,
            *GetSidSubAuthorityCount(label->Label.Sid) - 1), elevation.TokenIsElevated);
    }
    SetEnvironmentVariableA("VK_DRIVER_FILES", value);
    snprintf(value, sizeof(value), "%s\\vkprobe%s\\explicit", g_dir, BITS);
    SetEnvironmentVariableA("VK_LAYER_PATH", value);
    snprintf(value, sizeof(value), "%s\\vkprobe%s\\implicit", g_dir, BITS);
    SetEnvironmentVariableA("VK_IMPLICIT_LAYER_PATH", value);
    const char* clear[] = {"VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_DISABLE",
                           "VK_LOADER_LAYERS_ALLOW", "VK_ADD_LAYER_PATH", "VK_ADD_IMPLICIT_LAYER_PATH",
                           "VITREO_PROBE_I_ENABLE", "VITREO_PROBE_I_DISABLE"};
    for (int i = 0; i < 8; ++i) SetEnvironmentVariableA(clear[i], NULL);

    say("vkprobe bits=%s", BITS);
    g_vk = LoadLibraryA("vulkan-1.dll");
    if (!g_vk) { say("no vulkan-1.dll"); return 1; }
    gipa = (PFN_vkGetInstanceProcAddr)exp_("vkGetInstanceProcAddr");
    enum_layers = (PFN_vkEnumerateInstanceLayerProperties)exp_("vkEnumerateInstanceLayerProperties");
    enum_exts = (PFN_vkEnumerateInstanceExtensionProperties)exp_("vkEnumerateInstanceExtensionProperties");
    create_instance = (PFN_vkCreateInstance)exp_("vkCreateInstance");

    print_layers("S1");
    const char* ext_layers[] = {"VK_LAYER_VITREO_probe_a", "VK_LAYER_VITREO_probe_b", "VK_LAYER_VITREO_probe_missing",
                                "VK_LAYER_VITREO_probe_meta", "VK_LAYER_VITREO_probe_i", "VK_LAYER_VITREO_probe_unknown",
                                "VK_LAYER_VITREO_probe_noapi", "VK_LAYER_VITREO_probe_devtype",
                                "VK_LAYER_VITREO_probe_bigver", "VK_LAYER_VITREO_probe_v1", "VK_LAYER_VITREO_probe_n",
                                "VK_LAYER_VITREO_probe_nodesc", "VK_LAYER_VITREO_probe_noimpl"};
    for (int i = 0; i < 13; ++i) print_exts("S2", ext_layers[i]);
    say("S3 global has_implicit_ext=%d,%d has_layer_a_ext=%d,%d", global_has("VK_EXT_validation_flags"),
        global_has("VK_VITREO_probe_implicit"), global_has("VK_EXT_validation_features"),
        global_has("VK_VITREO_probe_instance_a"));

    VkInstance inst;
    const char* unknown[] = {"VK_LAYER_VITREO_probe_unknown"};
    make_instance("S4 unknown layer", 1, unknown, 0, NULL, &inst);
    destroy_instance(inst);
    const char* missing[] = {"VK_LAYER_VITREO_probe_missing"};
    make_instance("S4 missing library", 1, missing, 0, NULL, &inst);
    destroy_instance(inst);
    const char* noapi[] = {"VK_LAYER_VITREO_probe_noapi"};
    make_instance("S4 noapi", 1, noapi, 0, NULL, &inst);
    destroy_instance(inst);
    const char* devtype[] = {"VK_LAYER_VITREO_probe_devtype"};
    make_instance("S4 devtype", 1, devtype, 0, NULL, &inst);
    destroy_instance(inst);
    const char* bigver[] = {"VK_LAYER_VITREO_probe_bigver"};
    make_instance("S4 bigver", 1, bigver, 0, NULL, &inst);
    destroy_instance(inst);
    const char* nodesc[] = {"VK_LAYER_VITREO_probe_nodesc"};
    make_instance("S4 nodesc", 1, nodesc, 0, NULL, &inst);
    destroy_instance(inst);
    const char* layer_a[] = {"VK_LAYER_VITREO_probe_a"};
    const char* implicit_ext[] = {"VK_EXT_validation_flags"};
    make_instance("S4 ext of disabled implicit layer", 1, layer_a, 1, implicit_ext, &inst);
    destroy_instance(inst);
    const char* a_ext[] = {"VK_EXT_validation_features"};
    make_instance("S4 ext of layer not enabled", 0, NULL, 1, a_ext, &inst);
    destroy_instance(inst);
    const char* a_twice[] = {"VK_LAYER_VITREO_probe_a", "VK_LAYER_VITREO_probe_a"};
    make_instance("S4 duplicate layer", 2, a_twice, 0, NULL, &inst);
    destroy_instance(inst);
    const char* v1[] = {"VK_LAYER_VITREO_probe_v1"};
    make_instance("S4 interface 1", 1, v1, 0, NULL, &inst);
    destroy_instance(inst);

    set_env("VITREO_PROBE_I_ENABLE", "1");
    print_layers("S5");
    say("S5 global has_implicit_ext=%d,%d", global_has("VK_EXT_validation_flags"),
        global_has("VK_VITREO_probe_implicit"));
    print_exts("S5", "VK_LAYER_VITREO_probe_i");
    print_exts("S5", "VK_LAYER_VITREO_probe_b");
    uint32_t version = 0;
    say("S5 EnumerateInstanceVersion result=%d", ((PFN_vkEnumerateInstanceVersion)exp_("vkEnumerateInstanceVersion"))(
        &version));
    const char* ab[] = {"VK_LAYER_VITREO_probe_a", "VK_LAYER_VITREO_probe_b"};
    const char* ab_exts[] = {"VK_EXT_validation_features", "VK_EXT_validation_flags"};
    const char* unknown_exts[] = {"VK_VITREO_probe_instance_a", "VK_VITREO_probe_implicit"};
    make_instance("S5 a + unknown-name ext of a", 1, layer_a, 1, unknown_exts, &inst);
    destroy_instance(inst);
    make_instance("S5 no layers + unknown-name ext of enabled implicit", 0, NULL, 1, unknown_exts + 1, &inst);
    destroy_instance(inst);
    make_instance("S5 no layers + ext of enabled implicit", 0, NULL, 1, ab_exts + 1, &inst);
    destroy_instance(inst);
    if (make_instance("S5 a,b + layer exts", 2, ab, 2, ab_exts, &inst) == VK_SUCCESS) {
        device_flow(inst);
        destroy_instance(inst);
    }
    say("S5 instance destroyed");

    set_env("VK_INSTANCE_LAYERS", "VK_LAYER_VITREO_probe_b");
    make_instance("S6 VK_INSTANCE_LAYERS=b app=a", 1, layer_a, 0, NULL, &inst);
    destroy_instance(inst);
    set_env("VK_INSTANCE_LAYERS", NULL);
    set_env("VK_LOADER_LAYERS_ENABLE", "*probe_V1");
    make_instance("S7 VK_LOADER_LAYERS_ENABLE=*probe_V1 app=a", 1, layer_a, 0, NULL, &inst);
    destroy_instance(inst);
    set_env("VK_LOADER_LAYERS_ENABLE", NULL);
    set_env("VK_LOADER_LAYERS_DISABLE", "~implicit~");
    make_instance("S8 disable ~implicit~ app=a", 1, layer_a, 0, NULL, &inst);
    destroy_instance(inst);
    set_env("VK_LOADER_LAYERS_DISABLE", "VK_LAYER_VITREO_PROBE_A");
    make_instance("S8 disable PROBE_A app=a,b", 2, ab, 0, NULL, &inst);
    destroy_instance(inst);
    print_layers("S8");
    set_env("VK_LOADER_LAYERS_DISABLE", NULL);
    const char* meta[] = {"VK_LAYER_VITREO_probe_meta"};
    make_instance("S9 meta", 1, meta, 0, NULL, &inst);
    destroy_instance(inst);
    const char* meta_a[] = {"VK_LAYER_VITREO_probe_a", "VK_LAYER_VITREO_probe_meta"};
    make_instance("S9 a then meta", 2, meta_a, 0, NULL, &inst);
    destroy_instance(inst);
    set_env("VITREO_PROBE_I_DISABLE", "1");
    make_instance("S10 implicit enable+disable", 0, NULL, 0, NULL, &inst);
    destroy_instance(inst);
    set_env("VITREO_PROBE_I_DISABLE", NULL);
    set_env("VITREO_PROBE_I_ENABLE", "0");
    make_instance("S10 implicit enable=0", 0, NULL, 0, NULL, &inst);
    destroy_instance(inst);
    set_env("VITREO_PROBE_I_ENABLE", NULL);
    if (make_instance("S11 no layers", 0, NULL, 0, NULL, &inst) == VK_SUCCESS) {
        device_flow(inst);
        destroy_instance(inst);
    }
    say("vkprobe done");
    return 0;
}
