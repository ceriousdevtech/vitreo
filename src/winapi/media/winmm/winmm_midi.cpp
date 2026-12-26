/// @file winmm_midi.cpp
/// @brief winmm MIDI contracts with no MIDI port: only the MIDI mapper exists.
///
/// midiOutGetDevCaps of the mapper and midiOutOpen / midiInOpen /
/// midiStreamOpen, measured in tools/oracle_probe/s7_winmm_probe.expected.

#include "winapi/media/winmm/winmm_internal.hpp"
#include "audio/contracts/audio_capture.hpp"
#include <algorithm>
#include <mutex>

namespace vitreo::winapi::inline winmm {

namespace {

/// MIDIOUTCAPSA/W of the MIDI mapper (s7_winmm_probe info mo_caps_mapper).
[[nodiscard]] std::vector<u8> build_midi_mapper_caps(bool wide) {
    const usize name_bytes = wide ? 64 : 32;
    std::vector<u8> b(8 + name_bytes + 12, 0);
    put16(b, 0, MM_MICROSOFT);
    put16(b, 2, MM_MIDI_MAPPER);
    put32(b, 4, 0x0500);
    put_name(b, 8, kMidiMapperName, wide);
    put16(b, 8 + name_bytes, MOD_MAPPER);
    put16(b, 10 + name_bytes, 0);        // wVoices
    put16(b, 12 + name_bytes, 0);        // wNotes
    put16(b, 14 + name_bytes, 0xFFFF);   // wChannelMask
    put32(b, 16 + name_bytes, MIDICAPS_VOLUME | MIDICAPS_STREAM);
    return b;
}

} // namespace

namespace winmm_internal {

/// midiOutGetDevCapsA/W: no MIDI output port, only the MIDI mapper, whose
/// caps are copied min(cbmoc, sizeof) (info mo_caps_*_cb8 copies 8 bytes).
void midi_out_get_dev_caps(Marshaler& m, bool wide) {
    const u64 id = m.arg(0);
    const GuestAddr p = m.arg_ptr(1);
    const u32 cb = m.arg32(2);
    if (cb == 0) {
        m.set_return(MMSYSERR_NOERROR);
        return;
    }
    if (p == 0) {
        m.set_return(MMSYSERR_INVALPARAM);
        return;
    }
    if (!is_mapper_id(id)) {
        m.set_return(MMSYSERR_BADDEVICEID);
        return;
    }
    const std::vector<u8> caps = build_midi_mapper_caps(wide);
    (void)m.memory().write_bytes(p, reinterpret_cast<const Byte*>(caps.data()),
                                 std::min<usize>(cb, caps.size()));
    m.set_return(MMSYSERR_NOERROR);
}

/// midiOutOpen / midiInOpen / midiStreamOpen with no port: a NULL handle
/// pointer is INVALPARAM; otherwise *phandle = NULL and the id is rejected.
/// Only output has a mapper, which reports MIDIERR_NODEVICE (Learn
/// midiOutOpen: "No MIDI port was found. This error occurs only when the
/// mapper is opened."); input ids are all BADDEVICEID (mi_open_mapper).
void midi_open(Marshaler& m, bool output, u32 id) {
    const GuestAddr ph = m.arg_ptr(0);
    if (ph == 0) { // mo_open_null
        m.set_return(MMSYSERR_INVALPARAM);
        return;
    }
    (void)m.write_ptr(ph, 0); // mo_open_bad / mi_open_bad h=0
    m.set_return(output && id == MIDI_MAPPER ? MIDIERR_NODEVICE
                                             : MMSYSERR_BADDEVICEID);
}

} // namespace winmm_internal

} // namespace vitreo::winapi::winmm
