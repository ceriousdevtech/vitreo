// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_async.hpp"

namespace vitreo::winapi::inline mfplat {

namespace {
constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
} // namespace

u64 MfAsyncResultObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    const GuestAddr self = m.arg_ptr(0);
    const MfAsyncLayout L = MfAsyncLayout::of(m.cpu_is_64bit());
    switch (slot) {
        case 3: { // GetState(IUnknown** ppunkState)
            const GuestAddr out = m.arg_ptr(1);
            if (m_state == 0) return E_POINTER_HR;  // recorded: out untouched
            if (out == 0 || m.write_ptr(out, m_state).is_err()) {
                // Recorded "GetState(NULL): exception c0000005".
                (void)m.raise_access_violation(true, out);
                return E_POINTER_HR;
            }
            m_rt.add_ref(m, m_state);
            return S_OK_HR;
        }
        case 4: // GetStatus: hrStatusResult in the MFASYNCRESULT (guests may write it)
            return m.read_u32(self + L.status).value_or(S_OK_HR);
        case 5: // SetStatus(HRESULT)
            return m.write_u32(self + L.status, m.arg32(1)).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 6: { // GetObject(IUnknown** ppObject)
            const GuestAddr out = m.arg_ptr(1);
            if (m_object == 0) return E_POINTER_HR;  // recorded: out untouched
            if (out == 0 || m.write_ptr(out, m_object).is_err()) {
                (void)m.raise_access_violation(true, out);  // recorded exception
                return E_POINTER_HR;
            }
            m_rt.add_ref(m, m_object);
            return S_OK_HR;
        }
        case 7: // GetStateNoAddRef: the pointer, no reference (recorded refdelta=0)
            return m_state;
        default:
            return E_NOTIMPL_HR;
    }
}

void MfAsyncResultObject::on_final_release(Marshaler& m) {
    (void)m_rt.release(m, m_object);
    (void)m_rt.release(m, m_callback);
    (void)m_rt.release(m, m_state);
    m_object = m_callback = m_state = 0;
    if (m_on_destroy) m_on_destroy();
}

GuestAddr MfAsync::new_result(Marshaler& m, GuestAddr object, GuestAddr callback, GuestAddr state) {
    m_rt.add_ref(m, object);
    m_rt.add_ref(m, callback);
    m_rt.add_ref(m, state);
    if (m_lock) m_lock();
    auto obj = std::make_shared<MfAsyncResultObject>(m_rt, object, callback, state, m_unlock);
    const GuestAddr cell = m_rt.table.create(m, obj, MfIface::AsyncResult);
    if (cell == 0) {
        obj->on_final_release(m);
        return 0;
    }
    const MfAsyncLayout L = MfAsyncLayout::of(m.cpu_is_64bit());
    (void)m.write_ptr(cell + L.callback, callback);  // mfapi.h MFASYNCRESULT::pCallback
    (void)m.write_u32(cell + L.status, S_OK_HR);    // recorded "GetStatus default -> 0"
    return cell;
}

u32 MfAsync::create_result(Marshaler& m, GuestAddr object, GuestAddr callback, GuestAddr state,
                           GuestAddr out) {
    if (out == 0) return E_POINTER_HR;  // recorded "MFCreateAsyncResult(NULL out) -> 80004003"
    const GuestAddr cell = new_result(m, object, callback, state);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

GuestAddr MfAsync::callback_of(Marshaler& m, GuestAddr result) const {
    if (auto r = find(result)) return r->callback();
    const MfAsyncLayout L = MfAsyncLayout::of(m.cpu_is_64bit());
    return static_cast<GuestAddr>(m.read_ptr(result + L.callback).value_or(0));
}

u32 MfAsync::set_status(Marshaler& m, GuestAddr result, u32 hr) {
    if (find(result)) {
        const MfAsyncLayout L = MfAsyncLayout::of(m.cpu_is_64bit());
        return m.write_u32(result + L.status, hr).is_ok() ? S_OK_HR : E_POINTER_HR;
    }
    const u64 args[2] = {result, hr};
    return m_rt.call(m, result, 5, args, 2);
}

u32 MfAsync::status_of(Marshaler& m, GuestAddr result) {
    if (find(result)) {
        const MfAsyncLayout L = MfAsyncLayout::of(m.cpu_is_64bit());
        return m.read_u32(result + L.status).value_or(S_OK_HR);
    }
    const u64 args[1] = {result};
    return m_rt.call(m, result, 4, args, 1);
}

} // namespace vitreo::winapi::mfplat
