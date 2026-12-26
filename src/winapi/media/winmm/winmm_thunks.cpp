/// @file winmm_thunks.cpp
/// @brief The winmm.dll export table.
///
/// Split out of winmm.cpp.

#include "winapi/media/winmm/winmm_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "graphics/common/perf_diag.hpp"
#include "winapi/common/timer_resolution.hpp"
#include "core/base/diag_switches.hpp"
#include <cstdio>
#include <cstdlib>

namespace vitreo::winapi::inline winmm {

// timeGetTime -- returns milliseconds since system start
static void impl_timeGetTime(Marshaler& m) {
    // Counted because a guest that drives its simulation from this clock will
    // poll it far more often than it renders; the call rate relative to the
    // frame rate says whether the game loop is time-driven or frame-driven.
    perf::count(perf::Counter::mm_time_get_time);
    m.set_return(time_get_time());
}

namespace {

// ---- mmio --------------------------------------------------------------
void winmm_mmioOpenA(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioOpen(m, false); }
void winmm_mmioOpenW(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioOpen(m, true); }
void winmm_mmioStringToFOURCCA(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioStringToFOURCC(m, false); }
void winmm_mmioStringToFOURCCW(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioStringToFOURCC(m, true); }
void winmm_mmioInstallIOProcA(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioInstallIOProc(m, false); }
void winmm_mmioInstallIOProcW(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioInstallIOProc(m, true); }
void winmm_mmioRenameA(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioRename(m, false); }
void winmm_mmioRenameW(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioRename(m, true); }
void winmm_MmioDosIOProc(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioBuiltinIOProc(m, false); }
void winmm_MmioMemIOProc(Marshaler& m, WinmmManager& mgr) { mgr.impl_mmioBuiltinIOProc(m, true); }

// ---- aux: no auxiliary audio device ------------------------------------
void winmm_auxGetNumDevs(Marshaler& m) { m.set_return(0u); }
// auxGetDevCapsA / auxGetDevCapsW
void winmm_auxGetDevCaps(Marshaler& m) {
            (void)m.arg(0);  // UINT_PTR uDeviceID
            const GuestAddr caps = m.arg_ptr(1);
            const u32 size = m.arg32(2);
            if (size == 0) { m.set_return(MMSYSERR_NOERROR); return; }
            m.set_return(caps == 0 ? MMSYSERR_INVALPARAM : MMSYSERR_BADDEVICEID);
}
void winmm_auxGetVolume(Marshaler& m) {
        (void)m.arg32(0);
        m.set_return(m.arg_ptr(1) == 0 ? MMSYSERR_INVALPARAM : MMSYSERR_BADDEVICEID);
}
void winmm_auxSetVolume(Marshaler& m) {
        (void)m.arg32(0);
        (void)m.arg32(1);
        m.set_return(MMSYSERR_BADDEVICEID);
}
void winmm_auxOutMessage(Marshaler& m) {
        (void)m.arg32(0);
        m.set_return(MMSYSERR_BADDEVICEID);
}

// ---- waveOut -----------------------------------------------------------
void winmm_waveOutGetErrorTextA(Marshaler& m) { error_text(m, false, false); }
void winmm_waveOutGetErrorTextW(Marshaler& m) { error_text(m, true, false); }

// ---- MCI (winmm_mci.hpp) -----------------------------------------------
void winmm_mciSendCommandA(Marshaler& m, MciManager& mci) { mci.impl_mciSendCommand(m, false); }
void winmm_mciSendCommandW(Marshaler& m, MciManager& mci) { mci.impl_mciSendCommand(m, true); }
void winmm_mciSendStringA(Marshaler& m, MciManager& mci) { mci.impl_mciSendString(m, false); }
void winmm_mciSendStringW(Marshaler& m, MciManager& mci) { mci.impl_mciSendString(m, true); }
void winmm_mciGetErrorStringA(Marshaler& m, MciManager& mci) { mci.impl_mciGetErrorString(m, false); }
void winmm_mciGetErrorStringW(Marshaler& m, MciManager& mci) { mci.impl_mciGetErrorString(m, true); }
void winmm_mciGetDeviceIDA(Marshaler& m, MciManager& mci) { mci.impl_mciGetDeviceID(m, false); }
void winmm_mciGetDeviceIDW(Marshaler& m, MciManager& mci) { mci.impl_mciGetDeviceID(m, true); }
void winmm_mciGetDeviceIDFromElementIDA(Marshaler& m, MciManager& mci) { mci.impl_mciGetDeviceIDFromElementID(m, false); }
void winmm_mciGetDeviceIDFromElementIDW(Marshaler& m, MciManager& mci) { mci.impl_mciGetDeviceIDFromElementID(m, true); }

// timeBeginPeriod(uPeriod) -> TIMERR_NOERROR / TIMERR_NOCANDO
//
// Reference-counted process-wide, matching Windows: the effective
// resolution is the smallest period any caller holds, and a period outside
// the range timeGetDevCaps advertises is rejected rather than accepted and
// ignored. Sleep and the kernel32 wait paths read the effective value.
void winmm_timeBeginPeriod(Marshaler& m) {
        const u32 period = static_cast<u32>(m.arg(0));
        perf::count(perf::Counter::mm_begin_period);
        const bool accepted = timer_resolution_acquire(period);
        VITREO_TRACE("[winmm] timeBeginPeriod period=%u -> %s (effective=%u)\n",
                     period, accepted ? "TIMERR_NOERROR" : "TIMERR_NOCANDO",
                     timer_resolution_effective());
        m.set_return(accepted ? TIMERR_NOERROR : TIMERR_NOCANDO);
}

// timeEndPeriod(uPeriod) -> TIMERR_NOERROR / TIMERR_NOCANDO
void winmm_timeEndPeriod(Marshaler& m) {
        const u32 period = static_cast<u32>(m.arg(0));
        perf::count(perf::Counter::mm_end_period);
        const bool released = timer_resolution_release(period);
        VITREO_TRACE("[winmm] timeEndPeriod period=%u -> %s (effective=%u)\n",
                     period, released ? "TIMERR_NOERROR" : "TIMERR_NOCANDO",
                     timer_resolution_effective());
        m.set_return(released ? TIMERR_NOERROR : TIMERR_NOCANDO);
}

// timeSetEvent(uDelay, uResolution, lpTimeProc, dwUser, fuEvent) -> timer id
void winmm_timeSetEvent(Marshaler& m, WinmmManager& mgr) {
        const u32 delay = static_cast<u32>(m.arg(0));
        const u32 res = static_cast<u32>(m.arg(1));
        const auto proc = m.arg_ptr(2);
        // dwUser is DWORD_PTR: keep all 64 bits on x64 (Learn timeSetEvent).
        const u64 user = m.arg(3);
        const u32 flags = static_cast<u32>(m.arg(4));
        const u32 id = mgr.timer_create(delay, res, proc, user, flags);
        perf::count(perf::Counter::mm_timer_set);
        static const bool mm_timer_diag =
            switches::diag::mm_timer_diag.enabled();
        if (mm_timer_diag) {
            std::fprintf(stderr,
                         "[mm-timer-diag] create delay=%u resolution=%u "
                         "proc=0x%08x user=0x%llx flags=0x%x -> id=%u\n",
                         delay, res, static_cast<u32>(proc),
                         static_cast<unsigned long long>(user), flags, id);
            std::fflush(stderr);
        }
        VITREO_TRACE("[winmm] timeSetEvent delay=%u res=%u proc=0x%08x user=0x%llx "
                     "fuEvent=0x%x (type=%s periodic=%d) -> id=%u\n",
                     delay, res, static_cast<u32>(proc),
                     static_cast<unsigned long long>(user), flags,
                     (flags & 0x30) == 0x10 ? "EVENT_SET" :
                     (flags & 0x30) == 0x20 ? "EVENT_PULSE" : "FUNCTION",
                     (flags & 0x1) ? 1 : 0, id);
        m.set_return(id);
}

// timeKillEvent(uTimerID) -> TIMERR_NOERROR / MMSYSERR_INVALPARAM
void winmm_timeKillEvent(Marshaler& m, WinmmManager& mgr) {
        const u32 id = static_cast<u32>(m.arg(0));
        const bool killed = mgr.timer_destroy(id);
        perf::count(perf::Counter::mm_timer_kill);
        // An unknown id is TIMERR_NOCANDO on Windows 10 (winmm_timer_probe
        // kill_bad), not the MMSYSERR_INVALPARAM Learn lists.
        VITREO_TRACE("[winmm] timeKillEvent id=%u -> %s\n", id,
                     killed ? "TIMERR_NOERROR" : "TIMERR_NOCANDO");
        m.set_return(killed ? TIMERR_NOERROR : TIMERR_NOCANDO);
}

// timeGetDevCaps(ptc, cbtc) -> TIMERR_NOERROR with the supported period range
void winmm_timeGetDevCaps(Marshaler& m) {
        const auto caps = m.arg_ptr(0);
        const u32 size = static_cast<u32>(m.arg(1));
        // TIMECAPS { UINT wPeriodMin; UINT wPeriodMax; }
        // Learn: TIMERR_NOCANDO when ptc is NULL or cbtc is invalid
        // (winmm_timer_probe devcaps_null / devcaps_4 -> 0x61).
        if (caps == 0 || size < 8) {
            m.set_return(TIMERR_NOCANDO);
            return;
        }
        (void)m.write_u32(caps, 1);            // wPeriodMin: 1 ms
        (void)m.write_u32(caps + 4, 1000000);  // wPeriodMax: Windows' documented max
        m.set_return(TIMERR_NOERROR);
}

// ---- waveIn: the host capture devices (WinmmManager::impl_waveIn*) ------
void winmm_waveInGetDevCapsA(Marshaler& m, WinmmManager& mgr) { mgr.impl_waveInGetDevCaps(m, false); }
void winmm_waveInGetDevCapsW(Marshaler& m, WinmmManager& mgr) { mgr.impl_waveInGetDevCaps(m, true); }
void winmm_waveInGetErrorTextA(Marshaler& m) { error_text(m, false, false); }
void winmm_waveInGetErrorTextW(Marshaler& m) { error_text(m, true, false); }

// ---- MIDI: no port; midiOut has only the MIDI mapper --------------------
void winmm_midiOutGetNumDevs(Marshaler& m) { m.set_return(0u); }
void winmm_midiInGetNumDevs(Marshaler& m) { m.set_return(0u); }
void winmm_midiOutGetDevCapsA(Marshaler& m) { midi_out_get_dev_caps(m, false); }
void winmm_midiOutGetDevCapsW(Marshaler& m) { midi_out_get_dev_caps(m, true); }
void winmm_midiOutOpen(Marshaler& m) { midi_open(m, true, m.arg32(1)); }
void winmm_midiInOpen(Marshaler& m) { midi_open(m, false, m.arg32(1)); }
// midiStreamOpen(LPHMIDISTRM, LPUINT puDeviceID, DWORD cMidi, ...).
void winmm_midiStreamOpen(Marshaler& m) {
            const GuestAddr id_ptr = m.arg_ptr(1);
            if (id_ptr == 0) {
                m.set_return(MMSYSERR_INVALPARAM);
                return;
            }
            midi_open(m, true, m.read_u32(id_ptr).value_or(0));
}
// Every MIDI handle is invalid: no open ever succeeds (mo_close_bad,
// mo_short_bad, mo_reset_bad, mi_close_bad).
void winmm_midiInvalidHandle(Marshaler& m) { m.set_return(MMSYSERR_INVALHANDLE); }
// midiOutMessage / midiInMessage / midiOutGetVolume / midiOutSetVolume
// take a handle or a device id; neither exists.
void winmm_midiBadDeviceId(Marshaler& m) { m.set_return(MMSYSERR_BADDEVICEID); }
void winmm_midiOutGetErrorTextA(Marshaler& m) { error_text(m, false, true); }
void winmm_midiOutGetErrorTextW(Marshaler& m) { error_text(m, true, true); }
void winmm_midiInGetErrorTextA(Marshaler& m) { error_text(m, false, true); }
void winmm_midiInGetErrorTextW(Marshaler& m) { error_text(m, true, true); }

// ---- Mixer: no mixer device ---------------------------------------------
void winmm_mixerGetNumDevs(Marshaler& m) { m.set_return(0u); }
void winmm_mixerClose(Marshaler& m) { m.set_return(MMSYSERR_INVALHANDLE); }
// mixerGetID(HMIXEROBJ, UINT* puMxId, DWORD fdwId): *puMxId = -1 on
// every failure (mx_getid_badh / badid / badflag id=ffffffff).
void winmm_mixerGetID(Marshaler& m, WinmmManager& mgr) {
            const u64 object = m.arg(0);
            const GuestAddr id = m.arg_ptr(1);
            const u32 flags = m.arg32(2);
            if (id == 0) { // mx_getid_null
                m.set_return(MMSYSERR_INVALPARAM);
                return;
            }
            (void)m.write_u32(id, 0xFFFFFFFFu);
            if ((flags & ~(MIXER_OBJECTF_HANDLE | MIXER_OBJECTF_TYPEMASK)) != 0) {
                m.set_return(MMSYSERR_INVALFLAG);
                return;
            }
            m.set_return(mgr.mixer_object_status(object, flags));
}
void winmm_mixerGetLineInfoA(Marshaler& m, WinmmManager& mgr) { mixer_get_line_info(mgr, m, false); }
void winmm_mixerGetLineInfoW(Marshaler& m, WinmmManager& mgr) { mixer_get_line_info(mgr, m, true); }
void winmm_mixerGetLineControlsA(Marshaler& m, WinmmManager& mgr) { mixer_get_line_controls(mgr, m, false); }
void winmm_mixerGetLineControlsW(Marshaler& m, WinmmManager& mgr) { mixer_get_line_controls(mgr, m, true); }
void winmm_mixerGetControlDetailsA(Marshaler& m, WinmmManager& mgr) { mixer_control_details(mgr, m, false, false); }
void winmm_mixerGetControlDetailsW(Marshaler& m, WinmmManager& mgr) { mixer_control_details(mgr, m, true, false); }
void winmm_mixerSetControlDetails(Marshaler& m, WinmmManager& mgr) { mixer_control_details(mgr, m, false, true); }
// mixerMessage(HMIXER, UINT, DWORD_PTR, DWORD_PTR): an unknown handle is
// taken as a mixer id, and there is none (x_mx_msg_badh r=2).
void winmm_mixerMessage(Marshaler& m) { m.set_return(MMSYSERR_BADDEVICEID); }

// ---- Joystick -----------------------------------------------------------
//
// Vitreo has no joystick backend, so the correct report is zero devices.
// A guest that sees joyGetNumDevs() == 0 stops there; inventing a device
// and then failing joyGetPosEx would leave it polling a phantom stick.

// UINT joyGetNumDevs(void)
void winmm_joyGetNumDevs(Marshaler& m) {
            static const bool diag = std::getenv("VITREO_INPUT_DIAG") != nullptr;
            static thread_local unsigned count = 0;
            if (diag && count++ < 8) std::fprintf(stderr, "[joystick] joyGetNumDevs -> 0\n");
            m.set_return(0u);
}

// MMRESULT joyGetDevCapsA/W(UINT_PTR uJoyID, LPJOYCAPS pjc, UINT cbjc)
void winmm_joyGetDevCaps(Marshaler& m) {
        static const bool diag = std::getenv("VITREO_INPUT_DIAG") != nullptr;
        static thread_local unsigned count = 0;
        if (diag && count++ < 8)
            std::fprintf(stderr, "[joystick] joyGetDevCaps id=%llu -> NODRIVER\n",
                         static_cast<unsigned long long>(m.arg(0)));
        (void)m.arg(0);
        (void)m.arg(1);
        (void)m.arg(2);
        m.set_return(MMSYSERR_NODRIVER);
}

// MMRESULT joyGetPos(UINT uJoyID, LPJOYINFO pji)
void winmm_joyGetPos(Marshaler& m) {
            (void)m.arg(0); (void)m.arg(1);
            m.set_return(MMSYSERR_NODRIVER);
}

// MMRESULT joyGetPosEx(UINT uJoyID, LPJOYINFOEX pji)
void winmm_joyGetPosEx(Marshaler& m) {
            (void)m.arg(0);
            (void)m.arg(1);
            m.set_return(MMSYSERR_NODRIVER);
}

// MMRESULT joyGetThreshold / joySetThreshold / joySetCapture / joyReleaseCapture
void winmm_joyGetThreshold(Marshaler& m) {
            (void)m.arg(0); (void)m.arg(1);
            m.set_return(MMSYSERR_NODRIVER);
}
void winmm_joySetThreshold(Marshaler& m) {
            (void)m.arg(0); (void)m.arg(1);
            m.set_return(MMSYSERR_NODRIVER);
}
void winmm_joyReleaseCapture(Marshaler& m) {
            (void)m.arg(0);
            m.set_return(MMSYSERR_NODRIVER);
}

// ---- Error text ---------------------------------------------------------
// BOOL mciGetErrorStringA(MCIERROR mcierr, LPSTR pszText, UINT cchText)
//
// Vitreo implements no MCI commands, so every MCI error code the guest can
// be holding is one Vitreo never produced. Returning FALSE is what Windows
// does for an unrecognized code.
void winmm_mciGetErrorStringA_none(Marshaler& m) {
            (void)m.arg(0);
            const GuestAddr text = m.arg_ptr(1);
            if (text != 0 && m.arg(2) != 0) (void)m.write_u8(text, 0);
            m.set_return(0u);
}
void winmm_mciGetErrorStringW_none(Marshaler& m) {
            (void)m.arg(0);
            const GuestAddr text = m.arg_ptr(1);
            if (text != 0 && m.arg(2) != 0) (void)m.write_u16(text, 0);
            m.set_return(0u);
}

// ---- Tables, in registration order ------------------------------------

// PlaySound through waveOut (context: the WinmmManager).
constexpr ExportRow<WinmmManager> kWinmmHeadExports[] = {
    // ---- PlaySound ---------------------------------------------------------
    row<WinmmManager, &WinmmManager::impl_PlaySoundW>("PlaySoundW", 0, 12),
    row<WinmmManager, &WinmmManager::impl_PlaySoundA>("PlaySoundA", 0, 12),
    // Undecorated PlaySound is the ANSI entry point (winmm.lib PlaySound@12).
    row<WinmmManager, &WinmmManager::impl_PlaySoundA>("PlaySound", 0, 12),
    row<WinmmManager, &WinmmManager::impl_sndPlaySoundA>("sndPlaySoundA", 0, 8),
    row<WinmmManager, &WinmmManager::impl_sndPlaySoundW>("sndPlaySoundW", 0, 8),

    // timeGetTime -- 0 args, returns DWORD ms
    row<WinmmManager, impl_timeGetTime>("timeGetTime", 0, 0),

    // ---- mmio --------------------------------------------------------------
    // stdcall byte counts: libwinmm.a (i686) _mmioXxx@N.
    row<WinmmManager, winmm_mmioOpenA>("mmioOpenA", 0, 12),
    row<WinmmManager, winmm_mmioOpenW>("mmioOpenW", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioClose>("mmioClose", 0, 8),
    row<WinmmManager, &WinmmManager::impl_mmioRead>("mmioRead", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioWrite>("mmioWrite", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioSeek>("mmioSeek", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioGetInfo>("mmioGetInfo", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioSetInfo>("mmioSetInfo", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioSetBuffer>("mmioSetBuffer", 0, 16),
    row<WinmmManager, &WinmmManager::impl_mmioFlush>("mmioFlush", 0, 8),
    row<WinmmManager, &WinmmManager::impl_mmioAdvance>("mmioAdvance", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioSendMessage>("mmioSendMessage", 0, 16),
    row<WinmmManager, &WinmmManager::impl_mmioDescend>("mmioDescend", 0, 16),
    row<WinmmManager, &WinmmManager::impl_mmioAscend>("mmioAscend", 0, 12),
    row<WinmmManager, &WinmmManager::impl_mmioCreateChunk>("mmioCreateChunk", 0, 12),
    row<WinmmManager, winmm_mmioStringToFOURCCA>("mmioStringToFOURCCA", 0, 8),
    row<WinmmManager, winmm_mmioStringToFOURCCW>("mmioStringToFOURCCW", 0, 8),
    row<WinmmManager, winmm_mmioInstallIOProcA>("mmioInstallIOProcA", 0, 12),
    row<WinmmManager, winmm_mmioInstallIOProcW>("mmioInstallIOProcW", 0, 12),
    row<WinmmManager, winmm_mmioRenameA>("mmioRenameA", 0, 16),
    row<WinmmManager, winmm_mmioRenameW>("mmioRenameW", 0, 16),
    // The built-in DOS and MEM MMIOPROCs. Windows does not export them; the
    // guest reaches them through MMIOINFO.pIOProc or MMIO_FINDPROC.
    internal_row<WinmmManager, winmm_MmioDosIOProc>(kMmioDosIOProcExport, 0, 16),
    internal_row<WinmmManager, winmm_MmioMemIOProc>(kMmioMemIOProcExport, 0, 16),

    // ---- aux: no auxiliary audio device ------------------------------------
    // winmm_mmio_probe aux_*: Windows 11 reports no aux device. A zero-size
    // caps request succeeds untouched before anything else is checked
    // (aux_capsa_null_cb0), a NULL output is MMSYSERR_INVALPARAM, and every
    // device id, AUX_MAPPER included, is MMSYSERR_BADDEVICEID.
    row<WinmmManager, winmm_auxGetNumDevs>("auxGetNumDevs", 0, 0),
    row<WinmmManager, winmm_auxGetDevCaps>("auxGetDevCapsA", 0, 12),
    row<WinmmManager, winmm_auxGetDevCaps>("auxGetDevCapsW", 0, 12),
    row<WinmmManager, winmm_auxGetVolume>("auxGetVolume", 0, 8),
    row<WinmmManager, winmm_auxSetVolume>("auxSetVolume", 0, 8),
    row<WinmmManager, winmm_auxOutMessage>("auxOutMessage", 0, 16),

    // ---- waveOut -----------------------------------------------------------
    row<WinmmManager, &WinmmManager::impl_waveOutGetNumDevs>("waveOutGetNumDevs", 0, 0),
    row<WinmmManager, &WinmmManager::impl_waveOutGetDevCapsA>("waveOutGetDevCapsA", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveOutGetDevCapsW>("waveOutGetDevCapsW", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveOutOpen>("waveOutOpen", 0, 24),
    row<WinmmManager, &WinmmManager::impl_waveOutClose>("waveOutClose", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveOutPrepareHeader>("waveOutPrepareHeader", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveOutUnprepareHeader>("waveOutUnprepareHeader", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveOutWrite>("waveOutWrite", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveOutReset>("waveOutReset", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveOutPause>("waveOutPause", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveOutRestart>("waveOutRestart", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveOutGetPosition>("waveOutGetPosition", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveOutGetID>("waveOutGetID", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveOutMessage>("waveOutMessage", 0, 16),
    row<WinmmManager, &WinmmManager::impl_waveOutSetVolume>("waveOutSetVolume", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveOutGetVolume>("waveOutGetVolume", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveOutBreakLoop>("waveOutBreakLoop", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveOutUnsupportedControl>("waveOutGetPitch", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveOutUnsupportedControl>("waveOutSetPitch", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveOutUnsupportedControl>("waveOutGetPlaybackRate", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveOutUnsupportedControl>("waveOutSetPlaybackRate", 0, 8),
    row<WinmmManager, winmm_waveOutGetErrorTextA>("waveOutGetErrorTextA", 0, 12),
    row<WinmmManager, winmm_waveOutGetErrorTextW>("waveOutGetErrorTextW", 0, 12),
};

// ---- MCI (winmm_mci.hpp): context mgr.mci() ------------------------------
constexpr ExportRow<MciManager> kWinmmMciExports[] = {
    row<MciManager, winmm_mciSendCommandA>("mciSendCommandA", 0, 16),
    row<MciManager, winmm_mciSendCommandW>("mciSendCommandW", 0, 16),
    row<MciManager, winmm_mciSendStringA>("mciSendStringA", 0, 16),
    row<MciManager, winmm_mciSendStringW>("mciSendStringW", 0, 16),
    row<MciManager, winmm_mciGetErrorStringA>("mciGetErrorStringA", 0, 12),
    row<MciManager, winmm_mciGetErrorStringW>("mciGetErrorStringW", 0, 12),
    row<MciManager, winmm_mciGetDeviceIDA>("mciGetDeviceIDA", 0, 4),
    row<MciManager, winmm_mciGetDeviceIDW>("mciGetDeviceIDW", 0, 4),
    row<MciManager, winmm_mciGetDeviceIDFromElementIDA>("mciGetDeviceIDFromElementIDA", 0, 8),
    row<MciManager, winmm_mciGetDeviceIDFromElementIDW>("mciGetDeviceIDFromElementIDW", 0, 8),
    row<MciManager, &MciManager::impl_mciExecute>("mciExecute", 0, 4),
    row<MciManager, &MciManager::impl_mciGetCreatorTask>("mciGetCreatorTask", 0, 4),
    row<MciManager, &MciManager::impl_mciGetYieldProc>("mciGetYieldProc", 0, 8),
    row<MciManager, &MciManager::impl_mciSetYieldProc>("mciSetYieldProc", 0, 12),
};

// timers through the trailing mciGetErrorString pair (context: the WinmmManager).
constexpr ExportRow<WinmmManager> kWinmmTailExports[] = {
    row<WinmmManager, winmm_timeBeginPeriod>("timeBeginPeriod", 0, 4),
    row<WinmmManager, winmm_timeEndPeriod>("timeEndPeriod", 0, 4),
    row<WinmmManager, winmm_timeSetEvent>("timeSetEvent", 0, 20),
    row<WinmmManager, winmm_timeKillEvent>("timeKillEvent", 0, 4),
    row<WinmmManager, winmm_timeGetDevCaps>("timeGetDevCaps", 0, 8),

    // ---- waveIn: the host capture devices (WinmmManager::impl_waveIn*) ------
    row<WinmmManager, &WinmmManager::impl_waveInGetNumDevs>("waveInGetNumDevs", 0, 0),
    row<WinmmManager, winmm_waveInGetDevCapsA>("waveInGetDevCapsA", 0, 12),
    row<WinmmManager, winmm_waveInGetDevCapsW>("waveInGetDevCapsW", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveInOpen>("waveInOpen", 0, 24),
    row<WinmmManager, &WinmmManager::impl_waveInClose>("waveInClose", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveInPrepareHeader>("waveInPrepareHeader", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveInUnprepareHeader>("waveInUnprepareHeader", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveInAddBuffer>("waveInAddBuffer", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveInStart>("waveInStart", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveInStop>("waveInStop", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveInReset>("waveInReset", 0, 4),
    row<WinmmManager, &WinmmManager::impl_waveInGetPosition>("waveInGetPosition", 0, 12),
    row<WinmmManager, &WinmmManager::impl_waveInGetID>("waveInGetID", 0, 8),
    row<WinmmManager, &WinmmManager::impl_waveInMessage>("waveInMessage", 0, 16),
    row<WinmmManager, winmm_waveInGetErrorTextA>("waveInGetErrorTextA", 0, 12),
    row<WinmmManager, winmm_waveInGetErrorTextW>("waveInGetErrorTextW", 0, 12),

    // ---- MIDI: no port; midiOut has only the MIDI mapper --------------------
    row<WinmmManager, winmm_midiOutGetNumDevs>("midiOutGetNumDevs", 0, 0),
    row<WinmmManager, winmm_midiInGetNumDevs>("midiInGetNumDevs", 0, 0),
    row<WinmmManager, winmm_midiOutGetDevCapsA>("midiOutGetDevCapsA", 0, 12),
    row<WinmmManager, winmm_midiOutGetDevCapsW>("midiOutGetDevCapsW", 0, 12),
    row<WinmmManager, no_device_caps>("midiInGetDevCapsA", 0, 12),
    row<WinmmManager, no_device_caps>("midiInGetDevCapsW", 0, 12),
    row<WinmmManager, winmm_midiOutOpen>("midiOutOpen", 0, 20),
    row<WinmmManager, winmm_midiInOpen>("midiInOpen", 0, 20),
    row<WinmmManager, winmm_midiStreamOpen>("midiStreamOpen", 0, 24),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutClose", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutReset", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutShortMsg", 0, 8),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutLongMsg", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutPrepareHeader", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutUnprepareHeader", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutGetID", 0, 8),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutCachePatches", 0, 16),
    row<WinmmManager, winmm_midiInvalidHandle>("midiOutCacheDrumPatches", 0, 16),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInClose", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInReset", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInStart", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInStop", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInAddBuffer", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInPrepareHeader", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInUnprepareHeader", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiInGetID", 0, 8),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamClose", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamOut", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamPause", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamRestart", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamStop", 0, 4),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamPosition", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiStreamProperty", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiConnect", 0, 12),
    row<WinmmManager, winmm_midiInvalidHandle>("midiDisconnect", 0, 12),
    row<WinmmManager, winmm_midiBadDeviceId>("midiOutMessage", 0, 16),
    row<WinmmManager, winmm_midiBadDeviceId>("midiInMessage", 0, 16),
    row<WinmmManager, winmm_midiBadDeviceId>("midiOutGetVolume", 0, 8),
    row<WinmmManager, winmm_midiBadDeviceId>("midiOutSetVolume", 0, 8),
    row<WinmmManager, winmm_midiOutGetErrorTextA>("midiOutGetErrorTextA", 0, 12),
    row<WinmmManager, winmm_midiOutGetErrorTextW>("midiOutGetErrorTextW", 0, 12),
    row<WinmmManager, winmm_midiInGetErrorTextA>("midiInGetErrorTextA", 0, 12),
    row<WinmmManager, winmm_midiInGetErrorTextW>("midiInGetErrorTextW", 0, 12),

    // ---- Mixer: no mixer device ---------------------------------------------
    row<WinmmManager, winmm_mixerGetNumDevs>("mixerGetNumDevs", 0, 0),
    row<WinmmManager, &WinmmManager::impl_mixerOpen>("mixerOpen", 0, 20),
    row<WinmmManager, winmm_mixerClose>("mixerClose", 0, 4),
    row<WinmmManager, winmm_mixerGetID>("mixerGetID", 0, 12),
    row<WinmmManager, no_device_caps>("mixerGetDevCapsA", 0, 12),
    row<WinmmManager, no_device_caps>("mixerGetDevCapsW", 0, 12),
    row<WinmmManager, winmm_mixerGetLineInfoA>("mixerGetLineInfoA", 0, 12),
    row<WinmmManager, winmm_mixerGetLineInfoW>("mixerGetLineInfoW", 0, 12),
    row<WinmmManager, winmm_mixerGetLineControlsA>("mixerGetLineControlsA", 0, 12),
    row<WinmmManager, winmm_mixerGetLineControlsW>("mixerGetLineControlsW", 0, 12),
    row<WinmmManager, winmm_mixerGetControlDetailsA>("mixerGetControlDetailsA", 0, 12),
    row<WinmmManager, winmm_mixerGetControlDetailsW>("mixerGetControlDetailsW", 0, 12),
    row<WinmmManager, winmm_mixerSetControlDetails>("mixerSetControlDetails", 0, 12),
    row<WinmmManager, winmm_mixerMessage>("mixerMessage", 0, 16),

    // ---- Joystick -----------------------------------------------------------
    row<WinmmManager, winmm_joyGetNumDevs>("joyGetNumDevs", 0, 0),
    row<WinmmManager, winmm_joyGetDevCaps>("joyGetDevCapsA", 0, 12),
    row<WinmmManager, winmm_joyGetDevCaps>("joyGetDevCapsW", 0, 12),
    row<WinmmManager, winmm_joyGetPos>("joyGetPos", 0, 8),
    row<WinmmManager, winmm_joyGetPosEx>("joyGetPosEx", 0, 8),
    row<WinmmManager, winmm_joyGetThreshold>("joyGetThreshold", 0, 8),
    row<WinmmManager, winmm_joySetThreshold>("joySetThreshold", 0, 8),
    row<WinmmManager, winmm_joyReleaseCapture>("joyReleaseCapture", 0, 4),

    // ---- Error text ---------------------------------------------------------
    // Registered after the MciManager rows of the same names, so these take
    // the names; the earlier rows keep their slots.
    row<WinmmManager, winmm_mciGetErrorStringA_none>("mciGetErrorStringA", 0, 12),
    row<WinmmManager, winmm_mciGetErrorStringW_none>("mciGetErrorStringW", 0, 12),
};

}  // namespace

DllExports create_winmm_thunks(WinmmManager& mgr) {
    DllExports exports;

    append_rows(exports, kWinmmHeadExports, mgr);

    // ---- MCI (winmm_mci.hpp) -----------------------------------------------
    MciManager& mci = mgr.mci();
    append_rows(exports, kWinmmMciExports, mci);

    append_rows(exports, kWinmmTailExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::winmm
