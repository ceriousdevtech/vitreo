// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_async.hpp
/// @brief IMFAsyncResult (MFCreateAsyncResult) laid out as MFASYNCRESULT.
///
/// Contract sources: Learn IMFAsyncResult::*, MFCreateAsyncResult,
/// MFInvokeCallback, "Custom Asynchronous Result Objects", "Using Work
/// Queues" (the stock result locks the platform while it lives); SDK
/// mfapi.h tagMFASYNCRESULT (C layout: IMFAsyncResult vtable, OVERLAPPED,
/// pCallback, hrStatusResult, dwBytesTransferred, hEvent); recording
/// mf_core_probe{64,32}.expected section "IMFAsyncResult".

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"

#include <atomic>
#include <functional>
#include <memory>

namespace vitreo::winapi::inline mfplat {

/// MFASYNCRESULT field offsets (mfapi.h + minwinbase.h OVERLAPPED: 32 bytes
/// on x64, 20 on x86).
struct MfAsyncLayout {
    u32 callback;  ///< IMFAsyncCallback* pCallback
    u32 status;    ///< HRESULT hrStatusResult
    u32 bytes;     ///< DWORD dwBytesTransferred
    u32 event;     ///< HANDLE hEvent
    u32 size;
    [[nodiscard]] static constexpr MfAsyncLayout of(bool is64) {
        return is64 ? MfAsyncLayout{40, 48, 52, 56, 64} : MfAsyncLayout{24, 28, 32, 36, 40};
    }
};

class MfAsyncResultObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::AsyncResult;
    MfAsyncResultObject(MfRuntime& rt, GuestAddr object, GuestAddr callback, GuestAddr state,
                        std::function<void()> on_destroy)
        : m_rt(rt), m_object(object), m_callback(callback), m_state(state),
          m_on_destroy(std::move(on_destroy)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == MfObjectTable::iid(MfIface::AsyncResult)) return MfIface::AsyncResult;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    [[nodiscard]] u32 cell_bytes(MfIface, bool is64) const override { return MfAsyncLayout::of(is64).size; }
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] GuestAddr object() const { return m_object; }
    [[nodiscard]] GuestAddr callback() const { return m_callback; }
    [[nodiscard]] GuestAddr state() const { return m_state; }
    /// Host data an End* function reads back (MMCSS task id, byte counts).
    std::atomic<u64> payload{0};

private:
    MfRuntime& m_rt;
    GuestAddr m_object;
    GuestAddr m_callback;
    GuestAddr m_state;
    std::function<void()> m_on_destroy;
};

class MfAsync {
public:
    /// @p lock / @p unlock: MFLockPlatform / MFUnlockPlatform, which a stock
    /// result holds while it lives (Learn "Using Work Queues").
    MfAsync(MfRuntime& rt, std::function<void()> lock, std::function<void()> unlock)
        : m_rt(rt), m_lock(std::move(lock)), m_unlock(std::move(unlock)) {}

    /// MFCreateAsyncResult(punkObject, pCallback, punkState, ppAsyncResult):
    /// E_POINTER for NULL out (recorded); object, callback and state
    /// AddRef'd; no callback is allowed (recorded).
    [[nodiscard]] u32 create_result(Marshaler& m, GuestAddr object, GuestAddr callback, GuestAddr state,
                                    GuestAddr out);
    /// Host form: the new result's cell (the caller owns its one reference),
    /// or 0.
    [[nodiscard]] GuestAddr new_result(Marshaler& m, GuestAddr object, GuestAddr callback, GuestAddr state);
    [[nodiscard]] std::shared_ptr<MfAsyncResultObject> find(GuestAddr cell) const {
        return m_rt.table.find_as<MfAsyncResultObject>(cell);
    }
    /// pCallback of any MFASYNCRESULT in guest memory (Vitreo's or a custom
    /// result the guest built, Learn "Custom Asynchronous Result Objects").
    [[nodiscard]] GuestAddr callback_of(Marshaler& m, GuestAddr result) const;
    /// IMFAsyncResult::SetStatus / GetStatus on any result.
    u32 set_status(Marshaler& m, GuestAddr result, u32 hr);
    [[nodiscard]] u32 status_of(Marshaler& m, GuestAddr result);

private:
    MfRuntime& m_rt;
    std::function<void()> m_lock;
    std::function<void()> m_unlock;
};

} // namespace vitreo::winapi::mfplat
