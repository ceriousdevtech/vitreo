// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_builtin_converters.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_color_converter.hpp"
#include "winapi/media/mft/mft_resampler.hpp"
#include "winapi/media/mft/mft_video_processor.hpp"

namespace vitreo::winapi::inline mft {

void register_builtin_converters(MfPlatManager& mgr) {
    MfPlatManager* p = &mgr;
    // mf_m2_registry_probe: "catalogue audio effect CLSID_CResamplerMediaObject".
    mgr.transforms().register_host_class(mft::CLSID_CResamplerMediaObject, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfResamplerMft::create(*p, m, iid, out);
    });
    // mf_m2_registry_probe: "catalogue video effect CLSID_CColorConvertDMO".
    mgr.transforms().register_host_class(mft::CLSID_CColorConvertDMO, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfColorConverterMft::create(*p, m, iid, out);
    });
    // mf_m2_registry_probe: "catalogue video processor CLSID_VideoProcessorMFT".
    mgr.transforms().register_host_class(mft::CLSID_VideoProcessorMFT, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfVideoProcessorMft::create(*p, m, iid, out);
    });
}

}  // namespace vitreo::winapi::mft
