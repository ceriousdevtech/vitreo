// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/media/mf_bring_up.hpp"

#include "winapi/media/mf_inproc_classes.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_transform_catalogue.hpp"
#include "winapi/media/mft/mft_builtin_converters.hpp"
#include "winapi/media/mft/mft_builtin_decoders.hpp"

#include <cstdio>

namespace vitreo::winapi::inline media {

void bring_up_media_foundation(MfPlatManager& mgr, MfRegistry& registry, bool ws8) {
    if (!ws8) {
        const u32 a = unseed_inbox_transforms(registry);
        const u32 b = unseed_inbox_com_classes(registry);
        if (a != 0 || b != 0)
            std::fprintf(stderr, "[vitreo] mfplat: removing the inbox Media Foundation registrations failed (%08x %08x)\n",
                         a, b);
        return;
    }
    mgr.runtime().staged_contracts = true;
    register_builtin_decoders(mgr);
    register_builtin_converters(mgr);
    const u32 a = seed_inbox_transforms(registry);
    const u32 b = seed_inbox_com_classes(registry);
    if (a != 0 || b != 0)
        std::fprintf(stderr, "[vitreo] mfplat: writing the inbox Media Foundation registrations failed (%08x %08x)\n", a,
                     b);
}

}  // namespace vitreo::winapi::media
