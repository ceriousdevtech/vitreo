// SPDX-License-Identifier: LGPL-2.1-only
// Helper DLL imported by vulkan_layer_probe's layer "a". It sits next to the
// layer DLL (not next to the probe executable), so the layer only loads when
// the loader adds the layer's own directory to the dependency search.
#include <windows.h>
__declspec(dllexport) int vk_probe_dep_value(void) { return 42; }
