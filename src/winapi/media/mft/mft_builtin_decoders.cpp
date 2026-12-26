// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_builtin_decoders.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_audio_decoder.hpp"
#include "winapi/media/mft/mft_audio_profile.hpp"
#include "winapi/media/mft/mft_video_decoder.hpp"
#include "winapi/media/mft/mft_video_profile.hpp"

namespace vitreo::winapi::inline mft {

void register_builtin_decoders(MfPlatManager& mgr) {
    MfPlatManager* p = &mgr;
    mgr.transforms().register_host_class(mft::CLSID_CMSH264DecoderMFT, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfVideoDecoderMft::create(*p, h264_profile(), m, iid, out);
    });
    // The M2 catalogue's packaged HEVC entry (mf_transform_catalogue.cpp).
    mgr.transforms().register_packaged_host(u"Vitreo HEVC Video Decoder MFT", [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfVideoDecoderMft::create(*p, hevc_profile(), m, iid, out);
    });
    mgr.transforms().register_host_class(mft::CLSID_MSAACDecMFT, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfAudioDecoderMft::create(*p, aac_profile(), m, iid, out);
    });
    mgr.transforms().register_host_class(mft::CLSID_CMP3DecMediaObject, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfAudioDecoderMft::create(*p, mp3_profile(), m, iid, out);
    });
    mgr.transforms().register_host_class(mft::CLSID_CMSMPEGAudDecMFT, [p](Marshaler& m, const MfGuid& iid, GuestAddr out) {
        return MfAudioDecoderMft::create(*p, mpeg_audio_profile(), m, iid, out);
    });
}

}  // namespace vitreo::winapi::mft
