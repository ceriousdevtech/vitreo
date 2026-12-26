// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_byte_stream.hpp
/// @brief IMFByteStream over a file (MFCreateFile, MFBeginCreateFile,
/// MFCreateTempFile), over a guest IStream (MFCreateMFByteStreamOnStream(Ex)),
/// over another byte stream (MFCreateMFByteStreamWrapper), and IStream over
/// an IMFByteStream (MFCreateStreamOnMFByteStream(Ex)); asynchronous reads
/// and writes complete on MFASYNC_CALLBACK_QUEUE_IO.
///
/// Contract sources: Learn IMFByteStream and every method page,
/// MFBYTESTREAM_* capability bits, MFBYTESTREAM_SEEK_ORIGIN,
/// MFBYTESTREAM_SEEK_FLAG_CANCEL_PENDING_IO, MF_BYTESTREAM_ORIGIN_NAME /
/// MF_BYTESTREAM_LAST_MODIFIED_TIME, MFCreateFile, MFBeginCreateFile /
/// MFEndCreateFile / MFCancelCreateFile, MFCreateTempFile, the IStream
/// adapters and the wrapper, IStream / STATSTG (objidl.h), CreateFileW for
/// the access / share / disposition mapping; the numbers Learn leaves open
/// from mf_platform_probe "IMFByteStream file / temp / on IStream / async"
/// and mf_m1_addenda_probe "Byte stream length".

#pragma once

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_async.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_file_io.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_work_queues.hpp"

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace vitreo::winapi::inline mfplat {

class MfByteStreams;

/// Base of every IMFByteStream Vitreo implements: IMFByteStream slots,
/// IMFAttributes on its own cell, the asynchronous Begin/End pairs.
class MfByteStreamObject : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::ByteStream;
    explicit MfByteStreamObject(MfByteStreams& owner);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    // The byte-stream operations every kind implements (HRESULTs).
    [[nodiscard]] virtual u32 caps(Marshaler& m, u32& out) = 0;
    [[nodiscard]] virtual u32 length(Marshaler& m, u64& out) = 0;
    [[nodiscard]] virtual u32 set_length(Marshaler& m, u64 n) = 0;
    [[nodiscard]] virtual u32 position(Marshaler& m, u64& out) = 0;
    [[nodiscard]] virtual u32 set_position(Marshaler& m, u64 pos) = 0;
    [[nodiscard]] virtual u32 end_of_stream(Marshaler& m, bool& out) = 0;
    [[nodiscard]] virtual u32 read(Marshaler& m, GuestAddr buf, u32 n, u32& got) = 0;
    [[nodiscard]] virtual u32 write(Marshaler& m, GuestAddr buf, u32 n, u32& put) = 0;
    /// Seek(origin, offset, flags): the new position, or a failure that
    /// leaves *pqwCurrentPosition untouched.
    [[nodiscard]] virtual u32 seek(Marshaler& m, u32 origin, i64 offset, u32 flags, u64& pos) = 0;
    [[nodiscard]] virtual u32 flush(Marshaler& m) = 0;
    [[nodiscard]] virtual u32 close(Marshaler& m) = 0;

    MfAttributeStore attrs;

protected:
    [[nodiscard]] virtual bool has_get_service() const { return false; }
    [[nodiscard]] virtual bool is_closed() const = 0;
    /// Close waits for the asynchronous reads and writes in flight.
    void wait_pending();
    MfByteStreams& m_owner;
    MfRuntime& m_rt;

private:
    [[nodiscard]] u32 begin(Marshaler& m, bool write);
    [[nodiscard]] u32 end(Marshaler& m);
    std::mutex m_pending_mutex;
    std::condition_variable m_pending_cv;
    u32 m_pending{0};
};

/// The IStream of MFCreateStreamOnMFByteStream(Ex).
class MfStreamOnByteStream final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::Stream;
    MfStreamOnByteStream(MfByteStreams& owner, GuestAddr byte_stream);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

private:
    MfByteStreams& m_owner;
    GuestAddr m_bs;
};

/// The byte-stream factories.
class MfByteStreams {
public:
    MfByteStreams(MfRuntime& rt, MfAsync& async, MfWorkQueues& queues) : m_rt(rt), m_async(async), m_queues(queues) {}

    /// MFCreateFile(AccessMode, OpenMode, fFlags, pwszFileURL, ppIByteStream).
    [[nodiscard]] u32 create_file(Marshaler& m, u32 access, u32 open, u32 flags, GuestAddr url, GuestAddr out);
    /// MFBeginCreateFile(..., pCallback, pState, ppCancelCookie).
    [[nodiscard]] u32 begin_create_file(Marshaler& m, u32 access, u32 open, u32 flags, GuestAddr url, GuestAddr cb,
                                        GuestAddr state, GuestAddr cancel_cookie);
    [[nodiscard]] u32 end_create_file(Marshaler& m, GuestAddr result, GuestAddr out);
    [[nodiscard]] u32 cancel_create_file(Marshaler& m, GuestAddr cookie);
    /// MFCreateTempFile(AccessMode, OpenMode, fFlags, ppIByteStream).
    [[nodiscard]] u32 create_temp_file(Marshaler& m, u32 access, u32 open, u32 flags, GuestAddr out);
    /// MFCreateMFByteStreamOnStream(pStream, ppByteStream); @p ex: the Ex
    /// form taking any IUnknown.
    [[nodiscard]] u32 create_on_stream(Marshaler& m, GuestAddr stream, GuestAddr out, bool ex);
    /// MFCreateStreamOnMFByteStream(pByteStream, ppStream) (@p riid 0) and
    /// MFCreateStreamOnMFByteStreamEx(pByteStream, riid, ppv).
    [[nodiscard]] u32 create_stream_on(Marshaler& m, GuestAddr byte_stream, GuestAddr riid, GuestAddr out);
    /// MFCreateMFByteStreamWrapper(pStream, ppStreamWrapper).
    [[nodiscard]] u32 create_wrapper(Marshaler& m, GuestAddr byte_stream, GuestAddr out);

    MfRuntime& rt() { return m_rt; }
    MfAsync& async() { return m_async; }
    MfWorkQueues& queues() { return m_queues; }

    // ---- any IMFByteStream (Vitreo's directly, the guest's through its vtable)
    [[nodiscard]] u32 bs_caps(Marshaler& m, GuestAddr bs, u32& out);
    [[nodiscard]] u32 bs_length(Marshaler& m, GuestAddr bs, u64& out);
    [[nodiscard]] u32 bs_set_length(Marshaler& m, GuestAddr bs, u64 n);
    [[nodiscard]] u32 bs_position(Marshaler& m, GuestAddr bs, u64& out);
    [[nodiscard]] u32 bs_set_position(Marshaler& m, GuestAddr bs, u64 pos);
    [[nodiscard]] u32 bs_read(Marshaler& m, GuestAddr bs, GuestAddr buf, u32 n, u32& got);
    [[nodiscard]] u32 bs_write(Marshaler& m, GuestAddr bs, GuestAddr buf, u32 n, u32& put);
    [[nodiscard]] u32 bs_flush(Marshaler& m, GuestAddr bs);
    [[nodiscard]] u32 bs_close(Marshaler& m, GuestAddr bs);
    /// MFCreateFile over a host path (the file: scheme handler): @p cell is
    /// the new stream's cell, one reference.
    [[nodiscard]] u32 open_path(Marshaler& m, u32 access, u32 open, u32 flags, const std::u16string& path, GuestAddr& cell) {
        return open_file(m, access, open, flags, path, false, cell);
    }

private:
    friend class MfByteStreamObject;
    struct CreateOp {
        std::atomic<bool> cancelled{false};
        std::atomic<bool> done{false};
        GuestAddr created{0};  ///< the byte stream, held until MFEndCreateFile
    };
    [[nodiscard]] u32 open_file(Marshaler& m, u32 access, u32 open, u32 flags, const std::u16string& path,
                                bool temp, GuestAddr& cell);
    [[nodiscard]] u32 publish(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface, GuestAddr out);
    MfRuntime& m_rt;
    MfAsync& m_async;
    MfWorkQueues& m_queues;
    std::mutex m_mutex;
    std::map<GuestAddr, std::shared_ptr<CreateOp>> m_creates;  // by result cell (= cancel cookie)
    std::atomic<u64> m_temp_seq{0};
};

} // namespace vitreo::winapi::mfplat
