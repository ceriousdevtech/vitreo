// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_byte_stream.hpp"
#include "winapi/core/guest_text.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_FAIL_HR = 0x80004005u;
constexpr u32 E_UNEXPECTED_HR = 0x8000FFFFu;
constexpr u32 E_ACCESSDENIED_HR = 0x80070005u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_ABORT_HR = 0x80004004u;
constexpr u32 HANDLE_EOF_HR = 0x80070026u;        // HRESULT_FROM_WIN32(ERROR_HANDLE_EOF)
constexpr u32 INSUFFICIENT_BUFFER_HR = 0x8007007Au;
constexpr u32 MF_E_INVALIDREQUEST_HR = 0xC00D36B2u;
constexpr u32 MF_E_UNSUPPORTED_SERVICE_HR = 0xC00D36BAu;
constexpr u32 STG_E_INVALIDFUNCTION_HR = 0x80030001u;

// mfobjects.h
constexpr u32 MFBYTESTREAM_IS_READABLE = 0x1, MFBYTESTREAM_IS_WRITABLE = 0x2, MFBYTESTREAM_IS_SEEKABLE = 0x4,
              MFBYTESTREAM_DOES_NOT_USE_NETWORK = 0x800;
constexpr u32 MF_ACCESSMODE_READ = 1, MF_ACCESSMODE_WRITE = 2;
constexpr u32 MF_OPENMODE_FAIL_IF_NOT_EXIST = 0, MF_OPENMODE_FAIL_IF_EXIST = 1, MF_OPENMODE_RESET_IF_EXIST = 2,
              MF_OPENMODE_APPEND_IF_EXIST = 3, MF_OPENMODE_DELETE_IF_EXIST = 4;
constexpr u32 MF_FILEFLAGS_NOBUFFERING = 0x1, MF_FILEFLAGS_ALLOW_WRITE_SHARING = 0x2;
constexpr u32 msoBegin = 0, msoCurrent = 1;
// winnt.h / fileapi.h
constexpr u32 GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u;
constexpr u32 FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2;
constexpr u32 CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4, TRUNCATE_EXISTING = 5;
constexpr u32 FILE_ATTRIBUTE_NORMAL = 0x80, FILE_ATTRIBUTE_TEMPORARY = 0x100;
constexpr u32 FILE_FLAG_DELETE_ON_CLOSE = 0x04000000u, FILE_FLAG_NO_BUFFERING = 0x20000000u;
// objidl.h
constexpr u32 STREAM_SEEK_SET = 0, STREAM_SEEK_CUR = 1, STREAM_SEEK_END = 2;
constexpr u32 STATFLAG_DEFAULT = 0, STATFLAG_NONAME = 1;
constexpr u32 STGTY_STREAM = 2;
constexpr u32 STGM_READ = 0, STGM_WRITE = 1, STGM_READWRITE = 2;

// mfobjects.h: MF_BYTESTREAM_ORIGIN_NAME / MF_BYTESTREAM_LAST_MODIFIED_TIME
constexpr MfGuid MF_BYTESTREAM_ORIGIN_NAME =
    mf_guid(0xfc358288, 0x3cb6, 0x460c, 0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a);
constexpr MfGuid MF_BYTESTREAM_LAST_MODIFIED_TIME =
    mf_guid(0xfc35828b, 0x3cb6, 0x460c, 0xa4, 0x24, 0xb6, 0x68, 0x12, 0x60, 0x37, 0x5a);
// objidl.h / WindowsStorageCOM.h / windows.storage.streams.h
constexpr MfGuid IID_ISequentialStream = mf_guid(0x0c733a30, 0x2a1c, 0x11ce, 0xad, 0xe5, 0x00, 0xaa, 0x00, 0x44, 0x77, 0x3d);
constexpr MfGuid IID_IUnbufferedFileHandleProvider =
    mf_guid(0xa65c9109, 0x42ab, 0x4b94, 0xa7, 0xb1, 0xdd, 0x2e, 0x4e, 0x68, 0x51, 0x5e);
constexpr MfGuid IID_IRandomAccessStream =
    mf_guid(0x905a0fe1, 0xbc53, 0x11df, 0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda);

// IStream slots (objidl.h).
enum : u32 { kSRead = 3, kSWrite = 4, kSSeek = 5, kSSetSize = 6, kSCopyTo = 7, kSCommit = 8, kSRevert = 9,
             kSLockRegion = 10, kSUnlockRegion = 11, kSStat = 12, kSClone = 13 };
// IMFByteStream slots (mfobjects.h).
enum : u32 { kGetCapabilities = 3, kGetLength = 4, kSetLength = 5, kGetCurrentPosition = 6,
             kSetCurrentPosition = 7, kIsEndOfStream = 8, kRead = 9, kBeginRead = 10, kEndRead = 11,
             kWrite = 12, kBeginWrite = 13, kEndWrite = 14, kSeek = 15, kFlush = 16, kClose = 17 };

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// A by-value 64-bit argument: one slot on x64, two (low, high) on x86.
u64 arg64(Marshaler& m, usize index64, usize index32) {
    if (m.cpu_is_64bit()) return m.arg(index64);
    return (m.arg(index32) & 0xFFFFFFFFull) | (m.arg(index32 + 1) << 32);
}
void push64(std::vector<u64>& a, bool is64, u64 v) {
    if (is64) {
        a.push_back(v);
    } else {
        a.push_back(v & 0xFFFFFFFFu);
        a.push_back(v >> 32);
    }
}

constexpr guest_text::U16zLimits kUrlText{32768, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate};

struct Stage {
    MfRuntime& rt;
    GuestAddr at;
    Stage(MfRuntime& r, u64 n) : rt(r), at(r.task_alloc(n)) {}
    ~Stage() { rt.task_free(at); }
};

// ---------------------------------------------------------------------------
// File byte stream
// ---------------------------------------------------------------------------

class MfFileByteStream final : public MfByteStreamObject {
public:
    MfFileByteStream(MfByteStreams& owner, u64 handle, u32 access, u64 length)
        : MfByteStreamObject(owner), m_handle(handle), m_access(access), m_length(length) {}

    u32 caps(Marshaler&, u32& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Recorded: a closed stream reports no capabilities.
        out = m_closed ? 0u
                       : ((m_access & MF_ACCESSMODE_READ) ? MFBYTESTREAM_IS_READABLE : 0u) |
                             ((m_access & MF_ACCESSMODE_WRITE) ? MFBYTESTREAM_IS_WRITABLE : 0u) |
                             MFBYTESTREAM_IS_SEEKABLE | MFBYTESTREAM_DOES_NOT_USE_NETWORK;
        return S_OK_HR;
    }
    u32 length(Marshaler&, u64& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return MF_E_INVALIDREQUEST_HR;  // recorded "after Close GetLength"
        out = m_length;
        return S_OK_HR;
    }
    u32 set_length(Marshaler& m, u64 n) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return E_UNEXPECTED_HR;                         // recorded
        if ((m_access & MF_ACCESSMODE_WRITE) == 0) return E_FAIL_HR;  // recorded "SetLength on read stream"
        if (const u32 hr = files().set_size(m, m_handle, n); failed(hr)) return hr;
        // Recorded (mf_m1_addenda_probe "Byte stream length"): the position
        // is clamped to the new size; the reported length follows only when
        // a Flush wrote out data since the last write ("d" vs "a"/"c").
        if (m_pos > n) m_pos = n;
        if (m_flushed) m_length = n;
        m_flushed = false;
        m_dirty = false;
        return S_OK_HR;
    }
    u32 position(Marshaler&, u64& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        out = m_pos;  // recorded: also after Close
        return S_OK_HR;
    }
    u32 set_position(Marshaler&, u64 pos) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pos = pos;  // recorded: S_OK, past the end and after Close alike
        return S_OK_HR;
    }
    u32 end_of_stream(Marshaler&, bool& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return MF_E_INVALIDREQUEST_HR;
        out = m_pos >= m_length;
        return S_OK_HR;
    }
    u32 read(Marshaler& m, GuestAddr buf, u32 n, u32& got) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        got = 0;
        if (m_closed) return MF_E_INVALIDREQUEST_HR;
        // Recorded: at the end S_OK with 0; beyond it ERROR_HANDLE_EOF.
        if (m_pos > m_length) return HANDLE_EOF_HR;
        if (n == 0) return S_OK_HR;
        if (const u32 hr = files().read_at(m, m_handle, buf, n, m_pos, got); failed(hr)) return hr;
        m_pos += got;
        return S_OK_HR;
    }
    u32 write(Marshaler& m, GuestAddr buf, u32 n, u32& put) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return MF_E_INVALIDREQUEST_HR;
        if ((m_access & MF_ACCESSMODE_WRITE) == 0) return E_ACCESSDENIED_HR;  // recorded, count untouched
        if (const u32 hr = files().write_at(m, m_handle, buf, n, m_pos, put); failed(hr)) return hr;
        m_pos += put;
        u64 size = m_length;
        if (!failed(files().size(m, m_handle, size))) m_length = size;  // recorded: the file's size after it
        m_dirty = true;
        return S_OK_HR;
    }
    u32 seek(Marshaler&, u32 origin, i64 offset, u32 flags, u64& pos) override {
        (void)flags;  // MFBYTESTREAM_SEEK_FLAG_CANCEL_PENDING_IO: the I/O here is synchronous
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return MF_E_INVALIDREQUEST_HR;
        i64 at = 0;
        if (origin == msoBegin) at = offset;
        else if (origin == msoCurrent) at = static_cast<i64>(m_pos) + offset;
        else return E_INVALIDARG_HR;     // recorded "(MFBYTESTREAM_SEEK_ORIGIN)2"
        if (at < 0) return E_INVALIDARG_HR;  // recorded "before start", position kept
        m_pos = static_cast<u64>(at);
        pos = m_pos;
        return S_OK_HR;
    }
    u32 flush(Marshaler& m) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return E_INVALIDARG_HR;                                  // recorded
        if ((m_access & MF_ACCESSMODE_WRITE) == 0) return E_ACCESSDENIED_HR;  // recorded
        if (const u32 hr = files().flush(m, m_handle); failed(hr)) return hr;
        if (m_dirty) m_flushed = true;
        m_dirty = false;
        return S_OK_HR;
    }
    u32 close(Marshaler& m) override {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_closed) return E_INVALIDARG_HR;  // recorded "Close twice"
        }
        wait_pending();  // recorded "Close with a read pending": the read completes
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return E_INVALIDARG_HR;
        files().close(m, m_handle);
        m_closed = true;
        return S_OK_HR;
    }
    void on_final_release(Marshaler& m) override {
        bool open = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            open = !m_closed;
            m_closed = true;
        }
        if (open) files().close(m, m_handle);  // a temp file goes with it (delete on close)
        MfByteStreamObject::on_final_release(m);
    }

protected:
    bool has_get_service() const override { return true; }  // recorded "file stream QI IID_IMFGetService"
    bool is_closed() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_closed;
    }

private:
    MfFileIo& files() { return *m_rt.services.files; }
    mutable std::mutex m_mutex;
    u64 m_handle;
    u32 m_access;
    u64 m_length;
    u64 m_pos{0};
    bool m_closed{false};
    bool m_dirty{false};
    bool m_flushed{false};
};

// ---------------------------------------------------------------------------
// Byte stream over a guest IStream
// ---------------------------------------------------------------------------

class MfIStreamByteStream final : public MfByteStreamObject {
public:
    MfIStreamByteStream(MfByteStreams& owner, GuestAddr stream, u64 pos)
        : MfByteStreamObject(owner), m_stream(stream), m_pos(pos) {}

    u32 caps(Marshaler& m, u32& out) override {
        // Recorded: readable and seekable (the IStream's own mode does not
        // add IS_WRITABLE); one Stat(STATFLAG_NONAME) call.
        u64 size = 0;
        (void)stat_size(m, size);
        out = is_closed() ? 0u : (MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE);
        return S_OK_HR;
    }
    u32 length(Marshaler& m, u64& out) override {
        if (is_closed()) return MF_E_INVALIDREQUEST_HR;
        return stat_size(m, out);
    }
    u32 set_length(Marshaler& m, u64 n) override {
        if (is_closed()) return E_UNEXPECTED_HR;
        std::vector<u64> a{m_stream};
        push64(a, m.cpu_is_64bit(), n);
        return m_rt.call(m, m_stream, kSSetSize, a.data(), a.size());  // recorded "SetSize"
    }
    u32 position(Marshaler&, u64& out) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        out = m_pos;  // recorded: no IStream call
        return S_OK_HR;
    }
    u32 set_position(Marshaler&, u64 pos) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pos = pos;
        return S_OK_HR;
    }
    u32 end_of_stream(Marshaler& m, bool& out) override {
        if (is_closed()) return MF_E_INVALIDREQUEST_HR;
        u64 size = 0;
        if (const u32 hr = stat_size(m, size); failed(hr)) return hr;
        std::lock_guard<std::mutex> lock(m_mutex);
        out = m_pos >= size;
        return S_OK_HR;
    }
    u32 read(Marshaler& m, GuestAddr buf, u32 n, u32& got) override {
        return io(m, kSRead, buf, n, got);  // recorded "Seek,Read"
    }
    u32 write(Marshaler& m, GuestAddr buf, u32 n, u32& put) override {
        return io(m, kSWrite, buf, n, put);  // recorded "Seek,Write"
    }
    u32 seek(Marshaler&, u32 origin, i64 offset, u32 flags, u64& pos) override {
        (void)flags;
        if (is_closed()) return MF_E_INVALIDREQUEST_HR;
        std::lock_guard<std::mutex> lock(m_mutex);
        i64 at = 0;
        if (origin == msoBegin) at = offset;
        else if (origin == msoCurrent) at = static_cast<i64>(m_pos) + offset;
        else return E_INVALIDARG_HR;
        if (at < 0) return E_INVALIDARG_HR;
        m_pos = static_cast<u64>(at);  // recorded: no IStream call
        pos = m_pos;
        return S_OK_HR;
    }
    u32 flush(Marshaler& m) override {
        if (is_closed()) return E_INVALIDARG_HR;
        const u64 a[2] = {m_stream, 0};  // STGC_DEFAULT
        return m_rt.call(m, m_stream, kSCommit, a, 2);  // recorded "Commit"
    }
    u32 close(Marshaler&) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) return E_INVALIDARG_HR;
        m_closed = true;  // recorded: no IStream call
        return S_OK_HR;
    }
    void on_final_release(Marshaler& m) override {
        (void)m_rt.release(m, m_stream);
        MfByteStreamObject::on_final_release(m);
    }

protected:
    bool is_closed() const override {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_closed;
    }

private:
    u32 stat_size(Marshaler& m, u64& size) {
        const u32 bytes = m.cpu_is_64bit() ? 80u : 72u;  // sizeof(STATSTG)
        Stage s(m_rt, bytes);
        if (s.at == 0) return E_OUTOFMEMORY_HR;
        std::vector<u8> zero(bytes, 0);
        (void)m.memory().write_bytes(s.at, zero.data(), bytes);
        const u64 a[3] = {m_stream, s.at, STATFLAG_NONAME};
        const u32 hr = m_rt.call(m, m_stream, kSStat, a, 3);
        if (failed(hr)) return hr;
        size = m.read_u64(s.at + (m.cpu_is_64bit() ? 16u : 8u)).value_or(0);
        return S_OK_HR;
    }
    u32 io(Marshaler& m, u32 slot, GuestAddr buf, u32 n, u32& done) {
        if (is_closed()) return MF_E_INVALIDREQUEST_HR;
        std::lock_guard<std::mutex> lock(m_io);
        u64 pos = 0;
        {
            std::lock_guard<std::mutex> g(m_mutex);
            pos = m_pos;
        }
        const bool is64 = m.cpu_is_64bit();
        Stage s(m_rt, 8);
        if (s.at == 0) return E_OUTOFMEMORY_HR;
        std::vector<u64> a{m_stream};
        push64(a, is64, pos);
        a.push_back(STREAM_SEEK_SET);
        a.push_back(0);
        if (const u32 hr = m_rt.call(m, m_stream, kSSeek, a.data(), a.size()); failed(hr)) return hr;
        (void)m.write_u32(s.at, 0);
        const u64 b[4] = {m_stream, buf, n, s.at};
        const u32 hr = m_rt.call(m, m_stream, slot, b, 4);
        done = m.read_u32(s.at).value_or(0);
        std::lock_guard<std::mutex> g(m_mutex);
        m_pos = pos + done;
        return failed(hr) ? hr : S_OK_HR;
    }
    mutable std::mutex m_mutex;
    std::mutex m_io;
    GuestAddr m_stream;
    u64 m_pos;
    bool m_closed{false};
};

// ---------------------------------------------------------------------------
// MFCreateMFByteStreamWrapper
// ---------------------------------------------------------------------------

class MfWrapperByteStream final : public MfByteStreamObject {
public:
    MfWrapperByteStream(MfByteStreams& owner, GuestAddr inner, GuestAddr inner_attrs)
        : MfByteStreamObject(owner), m_inner(inner), m_inner_attrs(inner_attrs) {}
    [[nodiscard]] std::optional<u32> query_forward(Marshaler& m, const MfGuid& iid, GuestAddr riid,
                                                   GuestAddr out) override {
        // The wrapper's attributes are the wrapped stream's (recorded: the
        // wrapper holds the inner stream and its IMFAttributes).
        if (iid == MfObjectTable::iid(MfIface::Attributes)) {
            if (m_inner_attrs == 0) {
                (void)m.write_ptr(out, 0);
                return E_NOINTERFACE_HR;
            }
            return m_rt.query(m, m_inner_attrs, riid, out);
        }
        return std::nullopt;
    }
    u32 caps(Marshaler& m, u32& out) override { return m_owner.bs_caps(m, m_inner, out); }
    u32 length(Marshaler& m, u64& out) override { return m_owner.bs_length(m, m_inner, out); }
    u32 set_length(Marshaler& m, u64 n) override { return m_owner.bs_set_length(m, m_inner, n); }
    u32 position(Marshaler& m, u64& out) override { return m_owner.bs_position(m, m_inner, out); }
    u32 set_position(Marshaler& m, u64 pos) override { return m_owner.bs_set_position(m, m_inner, pos); }
    u32 end_of_stream(Marshaler& m, bool& out) override {
        if (auto own = m_rt.table.find_as<MfByteStreamObject>(m_inner)) return own->end_of_stream(m, out);
        Stage s(m_rt, 4);
        const u64 a[2] = {m_inner, s.at};
        const u32 hr = m_rt.call(m, m_inner, kIsEndOfStream, a, 2);
        out = m.read_u32(s.at).value_or(0) != 0;
        return hr;
    }
    u32 read(Marshaler& m, GuestAddr buf, u32 n, u32& got) override { return m_owner.bs_read(m, m_inner, buf, n, got); }
    u32 write(Marshaler& m, GuestAddr buf, u32 n, u32& put) override { return m_owner.bs_write(m, m_inner, buf, n, put); }
    u32 seek(Marshaler& m, u32 origin, i64 offset, u32 flags, u64& pos) override {
        if (auto own = m_rt.table.find_as<MfByteStreamObject>(m_inner)) return own->seek(m, origin, offset, flags, pos);
        Stage s(m_rt, 8);
        std::vector<u64> a{m_inner, origin};
        push64(a, m.cpu_is_64bit(), static_cast<u64>(offset));
        a.push_back(flags);
        a.push_back(s.at);
        const u32 hr = m_rt.call(m, m_inner, kSeek, a.data(), a.size());
        pos = m.read_u64(s.at).value_or(0);
        return hr;
    }
    u32 flush(Marshaler& m) override { return m_owner.bs_flush(m, m_inner); }
    u32 close(Marshaler& m) override {
        if (auto own = m_rt.table.find_as<MfByteStreamObject>(m_inner)) return own->close(m);
        const u64 a[1] = {m_inner};
        return m_rt.call(m, m_inner, kClose, a, 1);
    }
    void on_final_release(Marshaler& m) override {
        (void)m_rt.release(m, m_inner_attrs);
        (void)m_rt.release(m, m_inner);
        MfByteStreamObject::on_final_release(m);
    }

protected:
    bool is_closed() const override { return false; }

private:
    GuestAddr m_inner;
    GuestAddr m_inner_attrs;
};

} // namespace

// ---------------------------------------------------------------------------
// MfByteStreamObject
// ---------------------------------------------------------------------------

MfByteStreamObject::MfByteStreamObject(MfByteStreams& owner) : attrs(owner.rt()), m_owner(owner), m_rt(owner.rt()) {}

std::optional<MfIface> MfByteStreamObject::query(const MfGuid& iid) const {
    // Recorded: IMFByteStream, IMFAttributes (and IMFGetService on a file
    // stream); IStream, IMFByteStreamBuffering / CacheControl / TimeSeek and
    // IPropertyStore are refused.
    if (iid == MfObjectTable::iid(MfIface::ByteStream)) return MfIface::ByteStream;
    if (iid == MfObjectTable::iid(MfIface::Attributes)) return MfIface::Attributes;
    if (has_get_service() && iid == MfObjectTable::iid(MfIface::GetService)) return MfIface::GetService;
    return std::nullopt;
}

void MfByteStreamObject::on_final_release(Marshaler& m) { attrs.clear(m); }

void MfByteStreamObject::wait_pending() {
    if (MfWorkQueues::on_worker_thread()) return;  // a callback closing its own stream
    std::unique_lock<std::mutex> lock(m_pending_mutex);
    m_pending_cv.wait_for(lock, std::chrono::seconds(10), [&] { return m_pending == 0; });
}

u32 MfByteStreamObject::begin(Marshaler& m, bool write) {
    const GuestAddr self = m.arg_ptr(0);
    const GuestAddr buf = m.arg_ptr(1);
    const u32 n = m.arg32(2);
    const GuestAddr cb = m.arg_ptr(3);
    const GuestAddr state = m.arg_ptr(4);
    if (is_closed()) return MF_E_INVALIDREQUEST_HR;  // recorded "after Close BeginRead"
    if (cb == 0) return E_POINTER_HR;
    // Learn: the operation completes on MFASYNC_CALLBACK_QUEUE_IO and
    // invokes pCallback with a result whose status is the operation's and
    // whose byte count End* returns. Operations run in order (recorded "two
    // BeginRead": the second reads after the first).
    const GuestAddr result = m_owner.async().new_result(m, 0, cb, state);
    if (result == 0) return E_OUTOFMEMORY_HR;
    (void)m_rt.table.add_ref(self);  // held until the operation completes
    {
        std::lock_guard<std::mutex> lock(m_pending_mutex);
        ++m_pending;
    }
    MfByteStreams& owner = m_owner;
    MfRuntime& rt = m_rt;
    auto obj = rt.table.find_as<MfByteStreamObject>(self);
    const u32 hr = owner.queues().put_host(m, MfWorkQueues::kIo, [=, &owner, &rt](Marshaler& wm) {
        u32 count = 0;
        const u32 op = write ? obj->write(wm, buf, n, count) : obj->read(wm, buf, n, count);
        if (auto r = owner.async().find(result)) r->payload.store(count);
        (void)owner.async().set_status(wm, result, op);
        {
            std::lock_guard<std::mutex> lock(obj->m_pending_mutex);
            --obj->m_pending;
            obj->m_pending_cv.notify_all();
        }
        (void)owner.queues().put_owned(wm, MfWorkQueues::kIo, 0, result);
        (void)rt.table.release(wm, self);
    });
    if (failed(hr)) {
        {
            std::lock_guard<std::mutex> lock(m_pending_mutex);
            --m_pending;
        }
        (void)m_rt.release(m, result);
        (void)m_rt.table.release(m, self);
    }
    return hr;
}

u32 MfByteStreamObject::end(Marshaler& m) {
    const GuestAddr result = m.arg_ptr(1);
    const GuestAddr pcb = m.arg_ptr(2);
    if (result == 0 || pcb == 0) return E_INVALIDARG_HR;
    auto r = m_owner.async().find(result);
    if (!r) {
        // Recorded "EndRead(foreign result) -> 00000000": a result this
        // stream did not hand out carries no transfer.
        (void)m.write_u32(pcb, 0);
        return S_OK_HR;
    }
    (void)m.write_u32(pcb, static_cast<u32>(r->payload.load()));
    return m_owner.async().status_of(m, result);
}

u64 MfByteStreamObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::Attributes) return slot < 33 ? attrs.dispatch(slot, m) : E_NOTIMPL_HR;
    if (iface == MfIface::GetService) {
        // IMFGetService::GetService(REFGUID, REFIID, LPVOID*): this stream
        // offers no service (Learn: MF_E_UNSUPPORTED_SERVICE, *ppv NULL).
        if (slot != 3) return E_NOTIMPL_HR;
        if (const GuestAddr ppv = m.arg_ptr(3); ppv != 0) (void)m.write_ptr(ppv, 0);
        return MF_E_UNSUPPORTED_SERVICE_HR;
    }
    const bool is64 = m.cpu_is_64bit();
    switch (slot) {
        case kGetCapabilities: {
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_INVALIDARG_HR;
            u32 c = 0;
            const u32 hr = caps(m, c);
            if (!failed(hr)) (void)m.write_u32(p, c);
            return hr;
        }
        case kGetLength:
        case kGetCurrentPosition: {
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_INVALIDARG_HR;
            u64 v = 0;
            const u32 hr = slot == kGetLength ? length(m, v) : position(m, v);
            if (!failed(hr)) (void)m.write_u64(p, v);  // recorded: untouched on failure
            return hr;
        }
        case kSetLength: return set_length(m, arg64(m, 1, 1));
        case kSetCurrentPosition: return set_position(m, arg64(m, 1, 1));
        case kIsEndOfStream: {
            const GuestAddr p = m.arg_ptr(1);
            if (p == 0) return E_INVALIDARG_HR;
            bool e = false;
            const u32 hr = end_of_stream(m, e);
            if (!failed(hr)) (void)m.write_u32(p, e ? 1u : 0u);
            return hr;
        }
        case kRead:
        case kWrite: {
            const GuestAddr buf = m.arg_ptr(1);
            const u32 n = m.arg32(2);
            const GuestAddr pcb = m.arg_ptr(3);
            if (pcb == 0) return E_INVALIDARG_HR;  // recorded "Read(NULL count)"
            u32 done = 0;
            const u32 hr = slot == kRead ? read(m, buf, n, done) : write(m, buf, n, done);
            // Recorded: a refused write or a closed stream leaves the count
            // untouched; a read past the end reports 0.
            if (!failed(hr) || hr == HANDLE_EOF_HR) (void)m.write_u32(pcb, done);
            return hr;
        }
        case kBeginRead: return begin(m, false);
        case kBeginWrite: return begin(m, true);
        case kEndRead:
        case kEndWrite: return end(m);
        case kSeek: {
            const u32 origin = m.arg32(1);
            const i64 offset = static_cast<i64>(arg64(m, 2, 2));
            const u32 flags = m.arg32(is64 ? 3 : 4);
            const GuestAddr pcur = m.arg_ptr(is64 ? 4 : 5);
            if (pcur == 0) return E_INVALIDARG_HR;  // recorded "NULL out"
            u64 pos = 0;
            const u32 hr = seek(m, origin, offset, flags, pos);
            if (!failed(hr)) (void)m.write_u64(pcur, pos);
            return hr;
        }
        case kFlush: return flush(m);
        case kClose: return close(m);
        default: return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// IStream over an IMFByteStream
// ---------------------------------------------------------------------------

MfStreamOnByteStream::MfStreamOnByteStream(MfByteStreams& owner, GuestAddr byte_stream)
    : m_owner(owner), m_bs(byte_stream) {}

std::optional<MfIface> MfStreamOnByteStream::query(const MfGuid& iid) const {
    // Recorded: IMFByteStream and IMFAttributes refused.
    if (iid == MfObjectTable::iid(MfIface::Stream) || iid == IID_ISequentialStream) return MfIface::Stream;
    return std::nullopt;
}

void MfStreamOnByteStream::on_final_release(Marshaler& m) { (void)m_owner.rt().release(m, m_bs); }

u64 MfStreamOnByteStream::call(MfIface, u32 slot, Marshaler& m) {
    MfRuntime& rt = m_owner.rt();
    const bool is64 = m.cpu_is_64bit();
    switch (slot) {
        case kSRead:
        case kSWrite: {
            u32 done = 0;
            const u32 hr = slot == kSRead ? m_owner.bs_read(m, m_bs, m.arg_ptr(1), m.arg32(2), done)
                                          : m_owner.bs_write(m, m_bs, m.arg_ptr(1), m.arg32(2), done);
            if (const GuestAddr p = m.arg_ptr(3); p != 0) (void)m.write_u32(p, done);  // optional (Learn)
            return hr;
        }
        case kSSeek: {
            const i64 move = static_cast<i64>(arg64(m, 1, 1));
            const u32 origin = m.arg32(is64 ? 2 : 3);
            const GuestAddr out = m.arg_ptr(is64 ? 3 : 4);
            i64 base = 0;
            if (origin == STREAM_SEEK_SET) {
                base = 0;
            } else if (origin == STREAM_SEEK_CUR) {
                u64 p = 0;
                if (const u32 hr = m_owner.bs_position(m, m_bs, p); failed(hr)) return hr;
                base = static_cast<i64>(p);
            } else if (origin == STREAM_SEEK_END) {
                u64 l = 0;
                if (const u32 hr = m_owner.bs_length(m, m_bs, l); failed(hr)) return hr;
                base = static_cast<i64>(l);
            } else {
                return E_INVALIDARG_HR;  // recorded "IStream Seek(origin 7)"
            }
            const i64 at = base + move;
            if (at < 0) return STG_E_INVALIDFUNCTION_HR;  // Learn IStream::Seek: before the start
            if (const u32 hr = m_owner.bs_set_position(m, m_bs, static_cast<u64>(at)); failed(hr)) return hr;
            if (out != 0) (void)m.write_u64(out, static_cast<u64>(at));
            return S_OK_HR;
        }
        case kSSetSize: {
            // The size reaches the stream's reported length (recorded: the
            // wrapper reads 500 after SetSize(500)), so pending writes are
            // flushed first.
            (void)m_owner.bs_flush(m, m_bs);
            return m_owner.bs_set_length(m, m_bs, arg64(m, 1, 1));
        }
        case kSCopyTo: {
            // CopyTo(IStream* pstm, ULARGE_INTEGER cb, ULARGE_INTEGER* pcbRead,
            // ULARGE_INTEGER* pcbWritten) (Learn): read and write in chunks.
            const GuestAddr dst = m.arg_ptr(1);
            const u64 cb = arg64(m, 2, 2);
            const GuestAddr pread = m.arg_ptr(is64 ? 3 : 4);
            const GuestAddr pwritten = m.arg_ptr(is64 ? 4 : 5);
            if (dst == 0) return E_POINTER_HR;
            Stage s(rt, 0x10000 + 8);
            if (s.at == 0) return E_OUTOFMEMORY_HR;
            u64 total_read = 0, total_written = 0;
            u32 hr = S_OK_HR;
            while (total_read < cb) {
                const u32 chunk = static_cast<u32>(std::min<u64>(0x10000, cb - total_read));
                u32 got = 0;
                if (hr = m_owner.bs_read(m, m_bs, s.at, chunk, got); failed(hr) || got == 0) break;
                total_read += got;
                (void)m.write_u32(s.at + 0x10000, 0);
                const u64 a[4] = {dst, s.at, got, s.at + 0x10000};
                hr = rt.call(m, dst, kSWrite, a, 4);
                total_written += m.read_u32(s.at + 0x10000).value_or(0);
                if (failed(hr)) break;
            }
            if (pread != 0) (void)m.write_u64(pread, total_read);
            if (pwritten != 0) (void)m.write_u64(pwritten, total_written);
            return failed(hr) ? hr : S_OK_HR;
        }
        case kSCommit: return m_owner.bs_flush(m, m_bs);  // recorded S_OK
        case kSRevert:
        case kSLockRegion:
        case kSUnlockRegion: return STG_E_INVALIDFUNCTION_HR;  // recorded
        case kSStat: {
            const GuestAddr p = m.arg_ptr(1);
            const u32 flag = m.arg32(2);
            if (p == 0) return E_POINTER_HR;
            const u32 bytes = is64 ? 80u : 72u;
            std::vector<u8> b(bytes, 0);
            u64 len = 0;
            u32 caps = 0;
            (void)m_owner.bs_length(m, m_bs, len);
            (void)m_owner.bs_caps(m, m_bs, caps);
            const u32 type = STGTY_STREAM;
            const u32 mode = (caps & MFBYTESTREAM_IS_WRITABLE) ? ((caps & MFBYTESTREAM_IS_READABLE) ? STGM_READWRITE : STGM_WRITE)
                                                               : STGM_READ;
            std::memcpy(b.data() + (is64 ? 8 : 4), &type, 4);
            std::memcpy(b.data() + (is64 ? 16 : 8), &len, 8);
            std::memcpy(b.data() + (is64 ? 48 : 40), &mode, 4);
            if (m.memory().write_bytes(p, b.data(), bytes).is_err()) return E_POINTER_HR;
            // Recorded: STATFLAG_DEFAULT (a name asked for) is
            // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) with no name.
            return flag == STATFLAG_NONAME ? S_OK_HR : INSUFFICIENT_BUFFER_HR;
        }
        case kSClone: {
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            // A second stream over the same byte stream (recorded "Clone -> set").
            return m_owner.create_stream_on(m, m_bs, 0, out);
        }
        default: return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Any IMFByteStream
// ---------------------------------------------------------------------------

namespace {
template <class F>
u32 guest_out(MfRuntime& rt, Marshaler& m, GuestAddr bs, u32 slot, std::vector<u64> extra, F&& read) {
    Stage s(rt, 8);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u64(s.at, 0);
    std::vector<u64> a{bs};
    a.insert(a.end(), extra.begin(), extra.end());
    a.push_back(s.at);
    const u32 hr = rt.call(m, bs, slot, a.data(), a.size());
    read(s.at);
    return hr;
}
} // namespace

u32 MfByteStreams::bs_caps(Marshaler& m, GuestAddr bs, u32& out) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->caps(m, out);
    return guest_out(m_rt, m, bs, kGetCapabilities, {}, [&](GuestAddr p) { out = m.read_u32(p).value_or(0); });
}
u32 MfByteStreams::bs_length(Marshaler& m, GuestAddr bs, u64& out) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->length(m, out);
    return guest_out(m_rt, m, bs, kGetLength, {}, [&](GuestAddr p) { out = m.read_u64(p).value_or(0); });
}
u32 MfByteStreams::bs_position(Marshaler& m, GuestAddr bs, u64& out) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->position(m, out);
    return guest_out(m_rt, m, bs, kGetCurrentPosition, {}, [&](GuestAddr p) { out = m.read_u64(p).value_or(0); });
}
u32 MfByteStreams::bs_set_length(Marshaler& m, GuestAddr bs, u64 n) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->set_length(m, n);
    std::vector<u64> a{bs};
    push64(a, m.cpu_is_64bit(), n);
    return m_rt.call(m, bs, kSetLength, a.data(), a.size());
}
u32 MfByteStreams::bs_set_position(Marshaler& m, GuestAddr bs, u64 pos) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->set_position(m, pos);
    std::vector<u64> a{bs};
    push64(a, m.cpu_is_64bit(), pos);
    return m_rt.call(m, bs, kSetCurrentPosition, a.data(), a.size());
}
u32 MfByteStreams::bs_read(Marshaler& m, GuestAddr bs, GuestAddr buf, u32 n, u32& got) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->read(m, buf, n, got);
    return guest_out(m_rt, m, bs, kRead, {buf, n}, [&](GuestAddr p) { got = m.read_u32(p).value_or(0); });
}
u32 MfByteStreams::bs_write(Marshaler& m, GuestAddr bs, GuestAddr buf, u32 n, u32& put) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->write(m, buf, n, put);
    return guest_out(m_rt, m, bs, kWrite, {buf, n}, [&](GuestAddr p) { put = m.read_u32(p).value_or(0); });
}
u32 MfByteStreams::bs_close(Marshaler& m, GuestAddr bs) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->close(m);
    const u64 a[1] = {bs};
    return m_rt.call(m, bs, kClose, a, 1);
}

u32 MfByteStreams::bs_flush(Marshaler& m, GuestAddr bs) {
    if (auto own = m_rt.table.find_as<MfByteStreamObject>(bs)) return own->flush(m);
    const u64 a[1] = {bs};
    return m_rt.call(m, bs, kFlush, a, 1);
}

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

u32 MfByteStreams::publish(Marshaler& m, std::shared_ptr<MfObject> obj, MfIface iface, GuestAddr out) {
    const GuestAddr cell = m_rt.table.create(m, obj, iface);
    if (cell == 0) {
        obj->on_final_release(m);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfByteStreams::open_file(Marshaler& m, u32 access, u32 open, u32 flags, const std::u16string& path, bool temp,
                             GuestAddr& cell) {
    cell = 0;
    if (access < 1 || access > 3 || open > MF_OPENMODE_DELETE_IF_EXIST) return E_INVALIDARG_HR;
    if (!m_rt.services.files) return E_NOTIMPL_HR;
    // Learn MFCreateFile + CreateFileW: the open modes are the CreateFileW
    // dispositions; recorded: RESET_IF_EXIST needs write access
    // (TRUNCATE_EXISTING) and is E_INVALIDARG for a read stream; APPEND_IF_EXIST
    // opens at position 0; the stream shares reading, and writing only with
    // MF_FILEFLAGS_ALLOW_WRITE_SHARING ("second MFCreateFile(WRITE) -> 80070020").
    static constexpr u32 kDisposition[5] = {OPEN_EXISTING, CREATE_NEW, TRUNCATE_EXISTING, OPEN_ALWAYS, CREATE_ALWAYS};
    if (open == MF_OPENMODE_RESET_IF_EXIST && (access & MF_ACCESSMODE_WRITE) == 0) return E_INVALIDARG_HR;
    const u32 desired = ((access & MF_ACCESSMODE_READ) ? GENERIC_READ : 0u) | ((access & MF_ACCESSMODE_WRITE) ? GENERIC_WRITE : 0u);
    const u32 share = FILE_SHARE_READ | ((flags & MF_FILEFLAGS_ALLOW_WRITE_SHARING) ? FILE_SHARE_WRITE : 0u);
    u32 attrs = temp ? (FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE) : FILE_ATTRIBUTE_NORMAL;
    if (flags & MF_FILEFLAGS_NOBUFFERING) attrs |= FILE_FLAG_NO_BUFFERING;
    u64 handle = 0;
    if (const u32 hr = m_rt.services.files->open(m, path, desired, share, kDisposition[open], attrs, handle); failed(hr)) {
        return hr;
    }
    u64 size = 0, filetime = 0;
    (void)m_rt.services.files->size(m, handle, size);
    (void)m_rt.services.files->last_write_time(m, handle, filetime);
    auto bs = std::make_shared<MfFileByteStream>(*this, handle, access, size);
    // Recorded attributes: MF_BYTESTREAM_ORIGIN_NAME (the path as given) and
    // MF_BYTESTREAM_LAST_MODIFIED_TIME (a FILETIME blob).
    MfAttributeStore::Item name;
    name.key = MF_BYTESTREAM_ORIGIN_NAME;
    name.vt = kVtLpwstr;
    name.str = path;
    bs->attrs.set(m, name);
    std::vector<u8> ft(8);
    std::memcpy(ft.data(), &filetime, 8);
    bs->attrs.set_blob(m, MF_BYTESTREAM_LAST_MODIFIED_TIME, std::move(ft));
    cell = m_rt.table.create(m, bs, MfIface::ByteStream);
    if (cell == 0) {
        bs->on_final_release(m);
        return E_OUTOFMEMORY_HR;
    }
    return S_OK_HR;
}

u32 MfByteStreams::create_file(Marshaler& m, u32 access, u32 open, u32 flags, GuestAddr url, GuestAddr out) {
    if (url == 0 || out == 0) return E_POINTER_HR;  // recorded "(NULL url)" / "(NULL out)"
    GuestAddr cell = 0;
    if (const u32 hr = open_file(m, access, open, flags, guest_text::read_u16z(m.memory(), url, kUrlText).value_or(u""), false, cell); failed(hr)) return hr;
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfByteStreams::create_temp_file(Marshaler& m, u32 access, u32 open, u32 flags, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    if (!m_rt.services.files) return E_NOTIMPL_HR;
    std::u16string dir;
    if (const u32 hr = m_rt.services.files->temp_directory(m, dir); failed(hr)) return hr;
    // A fresh name in the temporary directory; recorded: the file exists
    // while the stream is open and is gone after its last release.
    char name[64];
    const u64 seq = m_temp_seq.fetch_add(1);
    const u64 salt = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::snprintf(name, sizeof name, "MFT%08llx%04llx.tmp", static_cast<unsigned long long>(salt & 0xFFFFFFFFull),
                  static_cast<unsigned long long>(seq & 0xFFFF));
    for (const char* c = name; *c; ++c) dir.push_back(static_cast<char16_t>(*c));
    GuestAddr cell = 0;
    if (const u32 hr = open_file(m, access, open, flags, dir, true, cell); failed(hr)) return hr;
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfByteStreams::begin_create_file(Marshaler& m, u32 access, u32 open, u32 flags, GuestAddr url, GuestAddr cb,
                                     GuestAddr state, GuestAddr cancel_cookie) {
    if (url == 0 || cb == 0) return E_POINTER_HR;
    const std::u16string path = guest_text::read_u16z(m.memory(), url, kUrlText).value_or(u"");
    const GuestAddr result = m_async.new_result(m, 0, cb, state);
    if (result == 0) return E_OUTOFMEMORY_HR;
    auto op = std::make_shared<CreateOp>();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_creates[result] = op;
    }
    // The cancel cookie is the operation's result (an IUnknown the caller
    // releases; recorded "cookie=set", a NULL ppCancelCookie allowed).
    if (cancel_cookie != 0) {
        m_rt.add_ref(m, result);
        (void)m.write_ptr(cancel_cookie, result);
    }
    const u32 hr = m_queues.put_host(m, MfWorkQueues::kIo, [this, op, result, access, open, flags, path](Marshaler& wm) {
        u32 status = E_ABORT_HR;  // recorded "MFCancelCreateFile immediately -> ... end=80004004"
        if (!op->cancelled.load()) {
            GuestAddr cell = 0;
            status = open_file(wm, access, open, flags, path, false, cell);
            op->created = cell;
        }
        op->done = true;
        (void)m_async.set_status(wm, result, status);
        (void)m_queues.put_owned(wm, MfWorkQueues::kIo, 0, result);
    });
    if (failed(hr)) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_creates.erase(result);
        }
        (void)m_rt.release(m, result);
    }
    return hr;
}

u32 MfByteStreams::end_create_file(Marshaler& m, GuestAddr result, GuestAddr out) {
    if (out == 0) return E_POINTER_HR;
    std::shared_ptr<CreateOp> op;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_creates.find(result);
        if (it == m_creates.end()) return E_INVALIDARG_HR;
        op = it->second;
        m_creates.erase(it);
    }
    const u32 status = m_async.status_of(m, result);
    if (failed(status)) {
        (void)m.write_ptr(out, 0);  // recorded "stream=null"
        return status;
    }
    (void)m.write_ptr(out, op->created);  // the operation's reference passes to the caller
    return S_OK_HR;
}

u32 MfByteStreams::cancel_create_file(Marshaler& m, GuestAddr cookie) {
    (void)m;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_creates.find(cookie);
    // Recorded: S_OK, also after the operation completed.
    if (it != m_creates.end()) it->second->cancelled = true;
    return S_OK_HR;
}

u32 MfByteStreams::create_on_stream(Marshaler& m, GuestAddr stream, GuestAddr out, bool ex) {
    if (stream == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(NULL): exception c0000005"
        return E_POINTER_HR;
    }
    if (out == 0) return E_POINTER_HR;
    Stage s(m_rt, 96 + 16 * 3);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    const GuestAddr riid = s.at, pout = s.at + 16, stat = s.at + 32;
    const auto qi_probe = [&](const MfGuid& iid) {
        (void)MfAttributeStore::write_guid(m, riid, iid);
        (void)m.write_u64(pout, 0);
        const u32 hr = m_rt.query(m, stream, riid, pout);
        const GuestAddr got = static_cast<GuestAddr>(m.read_ptr(pout).value_or(0));
        if (!failed(hr) && got != 0) (void)m_rt.release(m, got);
        return hr;
    };
    GuestAddr istream = stream;
    if (ex) {
        // Recorded call pattern of the Ex form: the IStream it needs (an
        // IUnknown without one is E_INVALIDARG), then IMFGetService,
        // IUnbufferedFileHandleProvider and IRandomAccessStream.
        (void)MfAttributeStore::write_guid(m, riid, MfObjectTable::iid(MfIface::Stream));
        (void)m.write_u64(pout, 0);
        if (failed(m_rt.query(m, stream, riid, pout))) return E_INVALIDARG_HR;
        istream = static_cast<GuestAddr>(m.read_ptr(pout).value_or(0));
        (void)m_rt.release(m, istream);  // the stream keeps its own reference below
        (void)qi_probe(MfObjectTable::iid(MfIface::GetService));
        (void)qi_probe(IID_IUnbufferedFileHandleProvider);
        (void)qi_probe(IID_IRandomAccessStream);
    }
    // Recorded: IMFGetService, then one Seek, then (non-Ex) Stat(STATFLAG_DEFAULT).
    // The non-Ex form starts at the stream's current position (Seek(0,
    // STREAM_SEEK_CUR)); the Ex form starts at 0 whatever the stream's
    // position (recorded "Ex(IStream) ... pos=0" on a stream left at 55).
    (void)qi_probe(MfObjectTable::iid(MfIface::GetService));
    std::vector<u64> a{istream};
    push64(a, m.cpu_is_64bit(), 0);
    a.push_back(ex ? STREAM_SEEK_SET : STREAM_SEEK_CUR);
    a.push_back(pout);
    (void)m.write_u64(pout, 0);
    if (const u32 hr = m_rt.call(m, istream, kSSeek, a.data(), a.size()); failed(hr)) return hr;
    const u64 pos = m.read_u64(pout).value_or(0);
    if (!ex) {
        const u32 bytes = m.cpu_is_64bit() ? 80u : 72u;
        std::vector<u8> zero(bytes, 0);
        (void)m.memory().write_bytes(stat, zero.data(), bytes);
        const u64 sa[3] = {istream, stat, STATFLAG_DEFAULT};
        if (!failed(m_rt.call(m, istream, kSStat, sa, 3))) {
            const auto name = m.read_ptr(stat);  // STATSTG.pwcsName: CoTaskMem the caller frees
            if (name.is_ok() && name.value() != 0) m_rt.task_free(static_cast<GuestAddr>(name.value()));
        }
    }
    m_rt.add_ref(m, istream);
    return publish(m, std::make_shared<MfIStreamByteStream>(*this, istream, pos), MfIface::ByteStream, out);
}

u32 MfByteStreams::create_stream_on(Marshaler& m, GuestAddr byte_stream, GuestAddr riid, GuestAddr out) {
    if (byte_stream == 0 || out == 0) return E_POINTER_HR;
    if (riid != 0) {
        MfGuid iid{};
        if (!MfAttributeStore::read_guid(m, riid, iid)) return E_POINTER_HR;
        // Recorded: IID_IStream answers, IID_IMFAttributes is E_INVALIDARG.
        if (iid != MfObjectTable::iid(MfIface::Stream) && iid != IID_ISequentialStream && iid != kIID_IUnknown) {
            (void)m.write_ptr(out, 0);
            return E_INVALIDARG_HR;
        }
    }
    m_rt.add_ref(m, byte_stream);  // recorded "bytestream refcount held by stream -> 2"
    return publish(m, std::make_shared<MfStreamOnByteStream>(*this, byte_stream), MfIface::Stream, out);
}

u32 MfByteStreams::create_wrapper(Marshaler& m, GuestAddr byte_stream, GuestAddr out) {
    if (byte_stream == 0 || out == 0) return E_POINTER_HR;
    Stage s(m_rt, 24);
    if (s.at == 0) return E_OUTOFMEMORY_HR;
    (void)MfAttributeStore::write_guid(m, s.at, MfObjectTable::iid(MfIface::Attributes));
    (void)m.write_u64(s.at + 16, 0);
    GuestAddr attrs = 0;
    if (!failed(m_rt.query(m, byte_stream, s.at, s.at + 16))) attrs = static_cast<GuestAddr>(m.read_ptr(s.at + 16).value_or(0));
    m_rt.add_ref(m, byte_stream);  // recorded "inner refcount held by wrapper -> 3" (stream + attributes)
    return publish(m, std::make_shared<MfWrapperByteStream>(*this, byte_stream, attrs), MfIface::ByteStream, out);
}

} // namespace vitreo::winapi::mfplat
