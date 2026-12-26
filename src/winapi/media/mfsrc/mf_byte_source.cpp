// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfsrc/mf_byte_source.hpp"

#include "winapi/media/mfplat/mft_driver.hpp"  // MfHostCallbackObject
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <algorithm>
#include <vector>

namespace vitreo::winapi::inline mfsrc {

namespace {

// IMFByteStream slots (mfobjects.h, generated table order).
enum : u32 { kSetCurrentPosition = 7, kBeginRead = 10, kEndRead = 11, kClose = 17 };

constexpr u32 kHrOk = 0;
constexpr u32 kHrPointer = 0x80004003u;      // E_POINTER
constexpr u32 kHrUnexpected = 0x8000FFFFu;   // E_UNEXPECTED
constexpr u32 kHrOutOfMemory = 0x8007000Eu;  // E_OUTOFMEMORY
constexpr u32 kHrNotImpl = 0x80004001u;      // E_NOTIMPL
constexpr u32 kInfinite = 0xFFFFFFFFu;
/// Guest staging for Vitreo's own streams (reused; one read per chunk).
constexpr u32 kOwnChunk = 64 * 1024;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

void push64(std::vector<u64>& a, bool is64, u64 v) {
    if (is64) {
        a.push_back(v);
    } else {
        a.push_back(v & 0xFFFFFFFFu);
        a.push_back(v >> 32);
    }
}

/// One BeginRead's completion: the IMFAsyncResult the stream invoked us
/// with, signalled through a guest event the reading thread waits on.
struct ReadWait {
    std::mutex mu;
    GuestAddr result{0};
    bool invoked{false};
};

}  // namespace

MfByteSource::MfByteSource(MfByteStreams& streams, Marshaler& m, GuestAddr byte_stream)
    : m_streams(streams), m_rt(streams.rt()), m_bs(byte_stream) {
    if (m_bs == 0) {
        m_open_hr = kHrPointer;
        m_closed = true;
        return;
    }
    m_rt.add_ref(m, m_bs);
    m_own = m_rt.table.find_as<MfByteStreamObject>(m_bs);
    if (const u32 hr = m_streams.bs_caps(m, m_bs, m_caps); failed(hr)) {
        m_open_hr = hr;
        note(hr);
    }
    u64 len = 0;
    m_length_hr = m_streams.bs_length(m, m_bs, len);
    // Learn IMFByteStream::GetLength: -1 when the length is unknown.
    if (!failed(m_length_hr) && len != ~u64{0}) m_length = len;
    if (failed(m_length_hr)) note(m_length_hr);
    u64 pos = 0;
    if (!failed(m_streams.bs_position(m, m_bs, pos))) {
        m_pos = pos;
        m_pos_known = true;
    }
}

MfByteSource::~MfByteSource() {
    // close() must have run on a guest thread; a source destroyed without it
    // leaks one reference rather than calling the guest from a destructor.
}

MfByteSource::Binding::Binding(MfByteSource& s, Marshaler& m) : m_s(s) {
    std::lock_guard<std::mutex> lock(s.m_mutex);
    m_prev = s.m_bound;
    s.m_bound = &m;
}

MfByteSource::Binding::~Binding() {
    std::lock_guard<std::mutex> lock(m_s.m_mutex);
    m_s.m_bound = m_prev;
}

void MfByteSource::note(u32 hr) {
    if (failed(hr)) m_last_hr.store(hr);
}

bool MfByteSource::seekable() const { return (m_caps & mfsrc::kByteStreamIsSeekable) != 0; }

std::optional<u64> MfByteSource::length() { return m_length; }

bool MfByteSource::ensure_staging(u32 n) {
    if (m_staging != 0 && m_staging_size >= n) return true;
    if (!m_rt.services.heap_alloc) return false;
    if (m_staging != 0 && m_rt.services.heap_free) m_rt.services.heap_free(m_staging);
    m_staging = m_rt.services.heap_alloc(std::max<u32>(n, 4096), 16);
    m_staging_size = m_staging ? std::max<u32>(n, 4096) : 0;
    return m_staging != 0;
}

vitreo::media::DemuxStatus MfByteSource::read_at(u64 offset, std::span<u8> out, usize& got) {
    got = 0;
    Marshaler* m = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m = m_bound;
    }
    if (m == nullptr || m_closed) return vitreo::media::DemuxStatus::IoError;
    if (out.empty()) return vitreo::media::DemuxStatus::Ok;
    // A stream that cannot seek reads forward only from where it is.
    if (!seekable() && (!m_pos_known || offset != m_pos)) return vitreo::media::DemuxStatus::NotSeekable;
    if (m_length && offset >= *m_length) return vitreo::media::DemuxStatus::Ok;  // nothing left: got = 0 = end
    const u32 want = static_cast<u32>(std::min<usize>(out.size(), 0x7FFFFFFFu));
    u32 n = 0;
    const u32 hr = m_own ? read_own(*m, offset, want, n) : read_guest(*m, offset, want, n);
    if (failed(hr)) {
        note(hr);
        return vitreo::media::DemuxStatus::IoError;
    }
    if (n != 0 && m->memory().read_bytes(m_staging, reinterpret_cast<Byte*>(out.data()), n).is_err()) {
        note(kHrUnexpected);
        return vitreo::media::DemuxStatus::IoError;
    }
    got = n;
    return vitreo::media::DemuxStatus::Ok;
}

u32 MfByteSource::read_own(Marshaler& m, u64 offset, u32 n, u32& got) {
    // Vitreo's own stream: its C++ methods, one Read per 64 KiB chunk into a
    // reused staging buffer (a short Read of a file stream is its end).
    got = 0;
    if (!ensure_staging(n)) return kHrOutOfMemory;
    if (m_own->set_position(m, offset) != kHrOk) return kHrUnexpected;
    m_pos = offset;
    m_pos_known = true;
    while (got < n) {
        const u32 chunk = std::min(n - got, kOwnChunk);
        u32 one = 0;
        m_reads.fetch_add(1);
        if (const u32 hr = m_own->read(m, m_staging + got, chunk, one); failed(hr)) return hr;
        got += one;
        m_pos += one;
        if (one < chunk) break;
    }
    return kHrOk;
}

u32 MfByteSource::read_guest(Marshaler& m, u64 offset, u32 n, u32& got) {
    got = 0;
    if (!m_rt.services.create_event || !m_rt.services.wait_any || !m_rt.services.set_event) return kHrNotImpl;
    if (!ensure_staging(n)) return kHrOutOfMemory;
    const bool is64 = m.cpu_is_64bit();
    // Recorded: the in-box handlers position the stream before each read.
    if (!m_pos_known || m_pos != offset) {
        std::vector<u64> a{m_bs};
        push64(a, is64, offset);
        if (const u32 hr = m_rt.call(m, m_bs, kSetCurrentPosition, a.data(), a.size()); failed(hr)) return hr;
        m_pos = offset;
        m_pos_known = true;
    }
    auto wait = std::make_shared<ReadWait>();
    const u64 ev = m_rt.services.create_event();
    MfRuntime& rt = m_rt;
    auto cb = std::make_shared<MfHostCallbackObject>([wait, ev, &rt](Marshaler& wm, GuestAddr result) {
        {
            std::lock_guard<std::mutex> lock(wait->mu);
            if (wait->invoked) return;
            wait->invoked = true;
            wait->result = result;
        }
        rt.add_ref(wm, result);
        rt.services.set_event(ev);
    });
    const GuestAddr cell = m_rt.table.create(m, cb, MfIface::AsyncCallback);
    if (cell == 0) {
        m_rt.services.close_handle(ev);
        return kHrOutOfMemory;
    }
    m_reads.fetch_add(1);
    const u64 br[5] = {m_bs, m_staging, n, cell, 0};
    u32 hr = m_rt.call(m, m_bs, kBeginRead, br, 5);
    if (!failed(hr)) {
        // The stream completes on its own thread or inline; either way the
        // event is set once and the wait returns (no MF lock is held here).
        (void)m_rt.services.wait_any(m, &ev, 1, kInfinite);
        GuestAddr result = 0;
        {
            std::lock_guard<std::mutex> lock(wait->mu);
            result = wait->result;
        }
        const GuestAddr pcb = m_rt.task_alloc(4);
        if (pcb == 0) {
            hr = kHrOutOfMemory;
        } else {
            (void)m.write_u32(pcb, 0);
            const u64 er[3] = {m_bs, result, pcb};
            hr = m_rt.call(m, m_bs, kEndRead, er, 3);
            got = std::min(m.read_u32(pcb).value_or(0), n);
            m_rt.task_free(pcb);
        }
        if (result) (void)m_rt.release(m, result);
        if (!failed(hr)) {
            const bool known = !failed(m_length_hr);
            if (got < n && (!known || offset + got < length())) m_short_reads.fetch_add(1);
            m_pos += got;
        } else {
            m_pos_known = false;
        }
    }
    (void)m_rt.table.release(m, cell);
    m_rt.services.close_handle(ev);
    return hr;
}

void MfByteSource::close(Marshaler& m, bool close_stream) {
    if (m_closed) return;
    m_closed = true;
    if (close_stream) {
        if (m_own) {
            (void)m_own->close(m);
        } else {
            const u64 a[1] = {m_bs};
            (void)m_rt.call(m, m_bs, kClose, a, 1);
        }
    }
    if (m_staging != 0 && m_rt.services.heap_free) m_rt.services.heap_free(m_staging);
    m_staging = 0;
    m_own.reset();
    (void)m_rt.release(m, m_bs);
}

}  // namespace vitreo::winapi::mfsrc
