// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_samples.hpp"

#include <atomic>
#include <cstdio>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_UNEXPECTED_HR = 0x8000FFFFu;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_E_BUFFERTOOSMALL_HR = 0xC00D36B1u;
constexpr u32 MF_E_NOTACCEPTING_HR = 0xC00D36B5u;
constexpr u32 MF_E_NO_SAMPLE_TIMESTAMP_HR = 0xC00D36C8u;
constexpr u32 MF_E_NO_SAMPLE_DURATION_HR = 0xC00D36C9u;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// IMFDesiredSample (mfidl.h) is never answered (recorded).

/// A 64-bit by-value argument at position @p i: one slot on x64, two on x86.
[[nodiscard]] i64 arg_i64(Marshaler& m, usize i) {
    if (m.cpu_is_64bit()) return static_cast<i64>(m.arg(i));
    return static_cast<i64>((m.arg(i) & 0xFFFFFFFFull) | (m.arg(i + 1) << 32));
}

} // namespace

std::optional<MfIface> MfSampleObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::Sample) || iid == MfObjectTable::iid(MfIface::Attributes)) {
        return MfIface::Sample;  // recorded: IMFAttributes answered (same object)
    }
    if (m_tracked && iid == MfObjectTable::iid(MfIface::TrackedSample)) return MfIface::TrackedSample;
    if (m_desired_iface && iid == MfObjectTable::iid(MfIface::DesiredSample)) return MfIface::DesiredSample;
    return std::nullopt;
}

std::optional<std::pair<i64, i64>> MfSampleObject::desired_time() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_desired;
}

u64 MfSampleObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::TrackedSample) {
        if (slot != 3) return E_NOTIMPL_HR;
        // SetAllocator(IMFAsyncCallback* pSampleAllocator, IUnknown* pUnkState)
        return set_allocator(m, m.arg_ptr(1), m.arg_ptr(2));
    }
    if (iface == MfIface::DesiredSample) {
        // Learn IMFDesiredSample (evr.h): Get 3, Set 4 and Clear 5 (both void).
        switch (slot) {
            case 3: {  // GetDesiredSampleTimeAndDuration(LONGLONG* phnsSampleTime, LONGLONG* phnsSampleDuration)
                const GuestAddr pt = m.arg_ptr(1), pd = m.arg_ptr(2);
                if (pt == 0 || pd == 0) return E_POINTER_HR;
                std::optional<std::pair<i64, i64>> d;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    d = m_desired;
                }
                if (!d) return 0xc00d36d6u;  // MF_E_NOT_AVAILABLE: no desired time was set
                if (m.write_u64(pt, static_cast<u64>(d->first)).is_err() ||
                    m.write_u64(pd, static_cast<u64>(d->second)).is_err()) {
                    return E_POINTER_HR;
                }
                return S_OK_HR;
            }
            case 4: {  // void SetDesiredSampleTimeAndDuration(LONGLONG hnsSampleTime, LONGLONG hnsSampleDuration)
                const i64 t = arg_i64(m, 1);
                const i64 d = arg_i64(m, m.cpu_is_64bit() ? 2 : 3);
                std::lock_guard<std::mutex> lock(m_mutex);
                m_desired = std::make_pair(t, d);
                return S_OK_HR;
            }
            case 5: {  // void Clear(): the desired time set by SetDesiredSampleTimeAndDuration goes
                std::lock_guard<std::mutex> lock(m_mutex);
                m_desired.reset();
                return S_OK_HR;
            }
            default: return E_NOTIMPL_HR;
        }
    }
    if (slot < 33) return attrs.dispatch(slot, m);
    return call_sample(slot, m);
}

bool MfSampleObject::on_last_release(Marshaler& m) {
    GuestAddr cb = 0, state = 0;
    HostReturn hook;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_tracked && m_host_return) {
            hook = std::move(m_host_return);
            m_host_return = nullptr;
        } else if (!m_tracked || m_alloc_cb == 0) {
            return false;  // recorded "Release with no allocator -> 0"
        }
        // Learn IMFTrackedSample: the allocator callback runs when the last
        // reference goes; the sample may then be handed out again, so the
        // allocator is consumed (SetAllocator succeeds afterwards).
        cb = m_alloc_cb;
        state = m_alloc_state;
        m_alloc_cb = m_alloc_state = 0;
    }
    if (hook) return hook(m, *this);
    // The hook is a construction requirement of MfSamples (never empty).
    const GuestAddr self = m_rt.table.primary_cell(*this);
    const bool queued = (*m_on_release)(m, self, cb, state);
    (void)m_rt.release(m, cb);
    (void)m_rt.release(m, state);
    return queued;
}

void MfSampleObject::on_final_release(Marshaler& m) {
    std::vector<GuestAddr> list;
    GuestAddr cb = 0, state = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        list.swap(m_list);
        m_parts.clear();
        cb = m_alloc_cb;
        state = m_alloc_state;
        m_alloc_cb = m_alloc_state = 0;
        m_host_return = nullptr;
    }
    for (GuestAddr b : list) (void)m_rt.release(m, b);
    (void)m_rt.release(m, cb);
    (void)m_rt.release(m, state);
    MfAttributeObject::on_final_release(m);
}

u32 MfSampleObject::set_allocator(Marshaler& m, GuestAddr cb, GuestAddr state) {
    if (cb == 0) return E_POINTER_HR;  // recorded "SetAllocator(NULL, NULL) -> 80004003"
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_alloc_cb != 0 || m_host_return) return MF_E_NOTACCEPTING_HR;  // recorded "SetAllocator second"
    m_rt.add_ref(m, cb);
    m_rt.add_ref(m, state);
    m_alloc_cb = cb;
    m_alloc_state = state;
    return S_OK_HR;
}

u32 MfSampleObject::set_host_return(HostReturn hook) {
    if (!hook || !m_tracked) return E_POINTER_HR;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_alloc_cb != 0 || m_host_return) return MF_E_NOTACCEPTING_HR;
    m_host_return = std::move(hook);
    return S_OK_HR;
}

void MfSampleObject::reset_for_reuse(Marshaler& m) {
    attrs.clear(m);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_parts.clear();
    m_time.reset();
    m_duration.reset();
    m_flags = 0;
}

namespace {
usize part_buffers(const std::vector<MfSampleObject::Part>& parts) {
    usize n = 0;
    for (const auto& p : parts) n += p.buffers;
    return n;
}
}  // namespace

void MfSampleObject::absorb(MfSampleObject& from) {
    std::vector<GuestAddr> moved;
    Part part;
    {
        std::lock_guard<std::mutex> lock(from.m_mutex);
        moved.swap(from.m_list);  // the references move with the buffers
        from.m_parts.clear();
        part.time = from.m_time.value_or(0);
        part.duration = from.m_duration.value_or(0);
    }
    part.buffers = moved.size();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_parts.empty() || part_buffers(m_parts) != m_list.size())
        m_parts = {Part{m_time.value_or(0), m_duration.value_or(0), m_list.size()}};
    m_list.insert(m_list.end(), moved.begin(), moved.end());
    m_parts.push_back(part);
    m_duration = m_duration.value_or(0) + part.duration;
}

usize MfSampleObject::part_count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_parts.size() < 2 || part_buffers(m_parts) != m_list.size()) return 0;
    return m_parts.size();
}

std::vector<std::pair<MfSampleObject::Part, std::vector<GuestAddr>>> MfSampleObject::take_parts() {
    std::vector<std::pair<Part, std::vector<GuestAddr>>> out;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_parts.size() < 2 || part_buffers(m_parts) != m_list.size()) return out;
    usize at = m_parts[0].buffers;
    for (usize i = 1; i < m_parts.size(); ++i) {
        const Part& p = m_parts[i];
        out.emplace_back(p, std::vector<GuestAddr>(m_list.begin() + static_cast<std::ptrdiff_t>(at),
                                                   m_list.begin() + static_cast<std::ptrdiff_t>(at + p.buffers)));
        at += p.buffers;
    }
    m_list.resize(m_parts[0].buffers);
    m_time = m_parts[0].time;
    m_duration = m_parts[0].duration;
    m_parts.clear();
    return out;
}

std::vector<GuestAddr> MfSampleObject::buffers() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_list;
}

void MfSampleObject::add_buffer(Marshaler& m, GuestAddr buffer) {
    m_rt.add_ref(m, buffer);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_list.push_back(buffer);
}

std::optional<i64> MfSampleObject::sample_time() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_time;
}
std::optional<i64> MfSampleObject::sample_duration() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_duration;
}
void MfSampleObject::set_sample_time(i64 t) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_time = t;
}
void MfSampleObject::set_sample_duration(i64 d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_duration = d;
}
u32 MfSampleObject::sample_flags() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_flags;
}
void MfSampleObject::set_sample_flags(u32 f) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_flags = f;
}

u32 MfSampleObject::total_length(Marshaler& m, u32& total) {
    total = 0;
    for (GuestAddr b : buffers()) {
        u32 cur = 0;
        if (const u32 hr = m_buffers.current_length_any(m, b, cur); failed(hr)) return hr;
        total += cur;
    }
    return S_OK_HR;
}

u64 MfSampleObject::call_sample(u32 slot, Marshaler& m) {
    switch (slot) {
        case 33: { // GetSampleFlags(DWORD*)
            std::lock_guard<std::mutex> lock(m_mutex);
            return m.write_u32(m.arg_ptr(1), m_flags).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 34: { // SetSampleFlags(DWORD)
            std::lock_guard<std::mutex> lock(m_mutex);
            m_flags = m.arg32(1);
            return S_OK_HR;
        }
        case 35:   // GetSampleTime(LONGLONG*)
        case 37: { // GetSampleDuration(LONGLONG*)
            const auto v = slot == 35 ? sample_time() : sample_duration();
            if (!v) return slot == 35 ? MF_E_NO_SAMPLE_TIMESTAMP_HR : MF_E_NO_SAMPLE_DURATION_HR;
            return m.write_u64(m.arg_ptr(1), static_cast<u64>(*v)).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 36: set_sample_time(arg_i64(m, 1)); return S_OK_HR;      // SetSampleTime(LONGLONG)
        case 38: set_sample_duration(arg_i64(m, 1)); return S_OK_HR;  // SetSampleDuration(LONGLONG)
        case 39: { // GetBufferCount(DWORD*)
            const u32 n = static_cast<u32>(buffers().size());
            return m.write_u32(m.arg_ptr(1), n).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 40: { // GetBufferByIndex(DWORD, IMFMediaBuffer**)
            const u32 i = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            GuestAddr b = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (i >= m_list.size()) return E_INVALIDARG_HR;  // recorded: out untouched
                b = m_list[i];
            }
            if (out == 0) return E_POINTER_HR;
            m_rt.add_ref(m, b);
            if (m.write_ptr(out, b).is_err()) {
                (void)m_rt.release(m, b);
                return E_POINTER_HR;
            }
            return S_OK_HR;
        }
        case 41: { // ConvertToContiguousBuffer(IMFMediaBuffer**)
            const GuestAddr out = m.arg_ptr(1);
            const std::vector<GuestAddr> list = buffers();
            if (list.empty()) return E_UNEXPECTED_HR;  // recorded: out untouched
            if (out == 0) return E_POINTER_HR;
            if (list.size() == 1) {  // recorded: that buffer itself, count stays 1
                m_rt.add_ref(m, list[0]);
                return m.write_ptr(out, list[0]).is_ok() ? S_OK_HR : E_POINTER_HR;
            }
            u32 total = 0;
            if (const u32 hr = total_length(m, total); failed(hr)) return hr;
            auto merged = m_buffers.new_memory(m, total, MfBuffers::kDefaultAlign);
            if (!merged) return E_OUTOFMEMORY_HR;
            const GuestAddr dst = merged->data();
            u32 at = 0;
            std::vector<u8> bytes;
            for (GuestAddr b : list) {
                GuestAddr data = 0;
                u32 cur = 0;
                if (const u32 hr = m_buffers.lock_any(m, b, data, nullptr, &cur); failed(hr)) {
                    merged->on_final_release(m);
                    return hr;
                }
                bytes.resize(cur);
                const bool ok = cur == 0 || (m.memory().read_bytes(data, bytes.data(), cur).is_ok() &&
                                             m.memory().write_bytes(dst + at, bytes.data(), cur).is_ok());
                (void)m_buffers.unlock_any(m, b);
                if (!ok) {
                    merged->on_final_release(m);
                    return E_POINTER_HR;
                }
                at += cur;
            }
            (void)merged->set_current_length(total);  // recorded cur=60 max=60
            const GuestAddr cell = m_rt.table.create(m, merged, MfIface::MediaBuffer);
            if (cell == 0) {
                merged->on_final_release(m);
                return E_OUTOFMEMORY_HR;
            }
            // The sample now holds only the merged buffer (recorded count 1;
            // a second call returns it).
            std::vector<GuestAddr> old;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                old.swap(m_list);
                m_list.push_back(cell);  // the creation reference is the sample's
            }
            for (GuestAddr b : old) (void)m_rt.release(m, b);
            m_rt.add_ref(m, cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 42: { // AddBuffer(IMFMediaBuffer*)
            const GuestAddr b = m.arg_ptr(1);
            if (b == 0) return E_INVALIDARG_HR;  // recorded
            add_buffer(m, b);
            return S_OK_HR;
        }
        case 43: { // RemoveBufferByIndex(DWORD)
            const u32 i = m.arg32(1);
            GuestAddr b = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (i >= m_list.size()) return E_INVALIDARG_HR;
                b = m_list[i];
                m_list.erase(m_list.begin() + i);
            }
            (void)m_rt.release(m, b);
            return S_OK_HR;
        }
        case 44: { // RemoveAllBuffers
            std::vector<GuestAddr> old;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                old.swap(m_list);
            }
            for (GuestAddr b : old) (void)m_rt.release(m, b);
            return S_OK_HR;
        }
        case 45: { // GetTotalLength(DWORD*)
            u32 total = 0;
            if (const u32 hr = total_length(m, total); failed(hr)) return hr;
            return m.write_u32(m.arg_ptr(1), total).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 46: { // CopyToBuffer(IMFMediaBuffer*)
            const GuestAddr dest = m.arg_ptr(1);
            if (dest == 0) return E_INVALIDARG_HR;  // recorded "CopyToBuffer NULL -> 80070057"
            u32 total = 0, max = 0;
            if (const u32 hr = total_length(m, total); failed(hr)) return hr;
            if (const u32 hr = m_buffers.max_length_any(m, dest, max); failed(hr)) return hr;
            if (max < total) return MF_E_BUFFERTOOSMALL_HR;  // recorded "short dest"
            GuestAddr dst = 0;
            if (const u32 hr = m_buffers.lock_any(m, dest, dst, nullptr, nullptr); failed(hr)) return hr;
            u32 at = 0;
            u32 hr = S_OK_HR;
            std::vector<u8> bytes;
            for (GuestAddr b : buffers()) {
                GuestAddr data = 0;
                u32 cur = 0;
                if (hr = m_buffers.lock_any(m, b, data, nullptr, &cur); failed(hr)) break;
                bytes.resize(cur);
                if (cur != 0 && (m.memory().read_bytes(data, bytes.data(), cur).is_err() ||
                                 m.memory().write_bytes(dst + at, bytes.data(), cur).is_err())) {
                    hr = E_POINTER_HR;
                }
                (void)m_buffers.unlock_any(m, b);
                if (failed(hr)) break;
                at += cur;
            }
            (void)m_buffers.unlock_any(m, dest);
            if (failed(hr)) return hr;
            return m_buffers.set_current_length_any(m, dest, total);  // recorded "exact dest cur 60"
        }
        default:
            return E_NOTIMPL_HR;
    }
}

u32 MfSamples::create(Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    auto s = std::make_shared<MfSampleObject>(m_rt, m_buffers, false, &m_release);
    const GuestAddr cell = m_rt.table.create(m, s, MfIface::Sample);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

std::shared_ptr<MfSampleObject> MfSamples::create_tracked_host(Marshaler& m) {
    auto s = std::make_shared<MfSampleObject>(m_rt, m_buffers, true, &m_release);
    if (m_rt.table.create(m, s, MfIface::Sample) == 0) return nullptr;
    return s;
}

u32 MfSamples::create_tracked(Marshaler& m, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    auto s = std::make_shared<MfSampleObject>(m_rt, m_buffers, true, &m_release);
    if (m_rt.table.create(m, s, MfIface::Sample) == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    const GuestAddr cell = m_rt.table.cell_for(m, s, MfIface::TrackedSample);
    if (cell == 0) {
        (void)m_rt.table.release_object(m, s);
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

} // namespace vitreo::winapi::mfplat
