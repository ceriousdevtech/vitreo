// SPDX-License-Identifier: LGPL-2.1-only
/// IWICStream's four backing types and inherited IStream methods.

#include "wic_istream.hpp"

#include "capsule/vfs/vfs.hpp"
#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline ole32 {
namespace {

#include "wic_stream_contract.inc"

// The HRESULTs and slot behavior below are covered by wic_stream_probe.
constexpr u32 kNotInitialized = 0x88982f0c;
constexpr u32 kWrongState = 0x88982f04;
constexpr u32 kValueOutOfRange = 0x88982f05;
constexpr u32 kBadFileAccessMode = 0x88982f48;
constexpr u32 kArithmeticOverflow = 0x80070216;
constexpr u32 kMediumFull = 0x80030070;
constexpr u32 kStreamType = 2;

constexpr u32 kInitStream = IStream_Clone + 1;
constexpr u32 kInitFile = kInitStream + 1;
constexpr u32 kInitMemory = kInitFile + 1;
constexpr u32 kInitRegion = kInitMemory + 1;
static_assert(kInitRegion + 1 == kWicStreamMethodNames.size());

bool failed(u32 hr) {
    return static_cast<i32>(hr) < 0;
}

u32 from_last_error() {
    const u32 code = get_last_error();
    return code ? 0x80070000u | (code & 0xffffu) : hresult::E_FAIL;
}

struct PreserveLastError {
    u32 saved{get_last_error()};
    ~PreserveLastError() { set_last_error(saved); }
};

template<typename Pointer>
struct GuestStatStg {
    Pointer name{};
    u32 type{};
    alignas(8) u64 size{};
    u64 modified{};
    u64 created{};
    u64 accessed{};
    u32 mode{};
    u32 locks{};
    Guid clsid{};
    u32 state{};
    u32 reserved{};
};
static_assert(sizeof(GuestStatStg<u32>) == StatSize32);
static_assert(sizeof(GuestStatStg<u64>) == StatSize64);
static_assert(offsetof(GuestStatStg<u32>, size) == StatSizeOffset32);
static_assert(offsetof(GuestStatStg<u64>, size) == StatSizeOffset64);

struct TaskScratch {
    ComCoreManager& mgr;
    GuestAddr address;
    TaskScratch(ComCoreManager& manager, u64 size)
        : mgr(manager), address(manager.co_task_mem_alloc_guest(size)) {}
    ~TaskScratch() { if (address) mgr.co_task_mem_free_guest(address); }
};

u64 wide_argument(Marshaler& m, usize index) {
    return m.cpu_is_64bit() ? m.arg(index)
        : static_cast<u64>(m.arg32(index)) | (static_cast<u64>(m.arg32(index + 1)) << 32);
}

u32 call_stream(ComCoreManager& mgr, Marshaler& m, GuestAddr stream, u32 slot) {
    const u64 args[]{stream};
    return mgr.call_guest_slot(m, stream, slot, args, std::size(args));
}

u32 call_seek(ComCoreManager& mgr, Marshaler& m, GuestAddr stream,
              u64 delta, u32 origin, GuestAddr output) {
    if (m.cpu_is_64bit()) {
        const u64 args[]{stream, delta, origin, output};
        return mgr.call_guest_slot(m, stream, IStream_Seek, args, std::size(args));
    }
    const u64 args[]{stream, static_cast<u32>(delta), delta >> 32, origin, output};
    return mgr.call_guest_slot(m, stream, IStream_Seek, args, std::size(args));
}

bool copy_guest_bytes(GuestMemory& memory, GuestAddr destination, GuestAddr source, usize size) {
    std::array<Byte, 4096> scratch{};
    const bool backwards = destination > source && destination - source < size;
    for (usize copied = 0; copied < size;) {
        const usize count = std::min(scratch.size(), size - copied);
        const usize offset = backwards ? size - copied - count : copied;
        if (memory.read_bytes(source + offset, scratch.data(), count).is_err() ||
            memory.write_bytes(destination + offset, scratch.data(), count).is_err()) {
            return false;
        }
        copied += count;
    }
    return true;
}

bool add_seek_delta(u64 base, i64 delta, u64& destination) {
    if (delta >= 0) {
        const auto advance = static_cast<u64>(delta);
        if (base > std::numeric_limits<u64>::max() - advance) return false;
        destination = base + advance;
        return true;
    }
    const auto retreat = 0u - static_cast<u64>(delta);
    if (base < retreat) return false;
    destination = base - retreat;
    return true;
}

} // namespace

enum class WicBacking { Uninitialized, Memory, File, Stream, Region };

struct WicStream {
    explicit WicStream(FileManager* file_manager) : files(file_manager) {}
    ~WicStream() {
        if (file) {
            const PreserveLastError preserve;
            (void)files->close_file(file);
        }
    }

    // A COM callback can reenter on the same thread. The WIC object table
    // lock is never held while consulting a delegate.
    std::recursive_mutex mutex;
    WicBacking backing = WicBacking::Uninitialized;
    FileManager* files;
    Handle file{};
    u32 access{};
    GuestAddr memory{};
    GuestAddr delegate{};
    u64 position{};
    u64 extent{};
    u64 offset{};
};

std::shared_ptr<WicStream> create_wic_stream(FileManager* files) {
    return std::make_shared<WicStream>(files);
}

void release_wic_stream(ComCoreManager& mgr, Marshaler& m, WicStream& stream) {
    std::lock_guard lock(stream.mutex);
    const auto delegate = std::exchange(stream.delegate, 0);
    if (delegate) (void)call_stream(mgr, m, delegate, IStream_Release);
}

namespace {

u32 unsupported_backend(std::string_view reason) {
    static std::once_flag missing_files;
    static std::once_flag missing_delegate;
    std::call_once(reason == "file manager unavailable" ? missing_files : missing_delegate, [&] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED windowscodecs.dll!IWICStream: %.*s\n",
                     static_cast<int>(reason.size()), reason.data());
    });
    return hresult::E_NOTIMPL;
}

u32 initialize_stream(ComCoreManager& mgr, Marshaler& m, WicStream& state, u32 slot) {
    if (state.backing != WicBacking::Uninitialized) return kWrongState;
    const auto input = m.arg_ptr(1);
    if (!input || input == m.arg_ptr(0)) return hresult::E_INVALIDARG;
    if (slot == kInitMemory) {
        state.memory = input;
        state.extent = m.arg32(2);
        state.backing = WicBacking::Memory;
        return hresult::S_OK;
    }
    if (slot == kInitFile) {
        const u32 access = m.arg32(2);
        if (access != GENERIC_READ && access != GENERIC_WRITE &&
            access != (GENERIC_READ | GENERIC_WRITE)) {
            return kBadFileAccessMode;
        }
        const auto path = m.read_wide_string(input);
        if (path.is_err()) return hresult::E_INVALIDARG;
        if (!state.files) return unsupported_backend("file manager unavailable");
        const PreserveLastError preserve;
        const u32 disposition = access == GENERIC_READ ? OPEN_EXISTING
            : access == GENERIC_WRITE ? CREATE_ALWAYS : OPEN_ALWAYS;
        const auto file = state.files->create_file(path.value(), access, FILE_SHARE_READ,
            disposition, static_cast<u32>(capsule::FileAttributes::Normal));
        if (file == 0 || file == static_cast<Handle>(-1) || file == 0xffffffffu) {
            return from_last_error();
        }
        state.file = file;
        state.access = access;
        state.backing = WicBacking::File;
        return hresult::S_OK;
    }

    if (!mgr.guest_call()) return unsupported_backend("guest IStream dispatcher unavailable");
    const auto table = m.read_ptr(input);
    if (table.is_err() || !table.value()) return hresult::E_INVALIDARG;
    const auto add_ref = m.read_ptr(table.value() + (m.cpu_is_64bit() ? 8u : 4u) * IStream_AddRef);
    if (add_ref.is_err() || !add_ref.value()) return hresult::E_INVALIDARG;
    (void)call_stream(mgr, m, input, IStream_AddRef);
    state.delegate = input;
    if (slot == kInitRegion) {
        state.offset = wide_argument(m, 2);
        state.extent = wide_argument(m, m.cpu_is_64bit() ? 3 : 4);
        state.backing = WicBacking::Region;
    } else {
        state.backing = WicBacking::Stream;
    }
    return hresult::S_OK;
}

u32 delegate_stat(ComCoreManager& mgr, Marshaler& m, WicStream& state,
                  GuestAddr output, u32 flags, u64* size = nullptr) {
    const u64 args[]{state.delegate, output, flags};
    const u32 hr = mgr.call_guest_slot(m, state.delegate, IStream_Stat, args, std::size(args));
    if (failed(hr)) return hr;
    const bool wide = m.cpu_is_64bit();
    const auto type_at = wide ? offsetof(GuestStatStg<u64>, type) : offsetof(GuestStatStg<u32>, type);
    const auto mode_at = wide ? offsetof(GuestStatStg<u64>, mode) : offsetof(GuestStatStg<u32>, mode);
    // Windows keeps the delegate's metadata, including any task-allocated
    // name, while identifying the wrapper as a stream with unspecified mode.
    if (m.write_u32(output + type_at, kStreamType).is_err() ||
        m.write_u32(output + mode_at, 0).is_err()) {
        return hresult::E_POINTER;
    }
    if (state.backing != WicBacking::Region) return hr;
    const auto location = output + (wide ? StatSizeOffset64 : StatSizeOffset32);
    const auto current = m.read_u64(location);
    if (current.is_err()) return hresult::E_POINTER;
    const bool beyond = current.value() < state.offset;
    const u64 limit = beyond ? std::numeric_limits<u64>::max()
                             : std::min(state.extent, current.value() - state.offset);
    if (m.write_u64(location, limit).is_err()) return hresult::E_POINTER;
    if (size) *size = limit;
    return beyond ? kArithmeticOverflow : hr;
}

u32 seek(ComCoreManager& mgr, Marshaler& m, WicStream& state) {
    const auto raw = wide_argument(m, 1);
    const auto delta = std::bit_cast<i64>(raw);
    const u32 origin = m.arg32(m.cpu_is_64bit() ? 2 : 3);
    const auto output = m.arg_ptr(m.cpu_is_64bit() ? 3 : 4);
    if (state.backing == WicBacking::Stream) {
        return call_seek(mgr, m, state.delegate, raw, origin, output);
    }
    if (origin > STREAM_SEEK_END) return hresult::E_INVALIDARG;
    if (state.backing == WicBacking::File) {
        const PreserveLastError preserve;
        const auto position = state.files->set_file_pointer64(state.file, delta, origin);
        if (!position) return from_last_error();
        if (output && m.write_u64(output, *position).is_err()) return hresult::E_POINTER;
        return hresult::S_OK;
    }

    u64 base = origin == STREAM_SEEK_CUR ? state.position : 0;
    if (origin == STREAM_SEEK_END) {
        if (state.backing == WicBacking::Memory) {
            base = state.extent;
        } else {
            const TaskScratch stat(mgr, m.cpu_is_64bit() ? StatSize64 : StatSize32);
            if (!stat.address) return hresult::E_OUTOFMEMORY;
            const auto hr = delegate_stat(mgr, m, state, stat.address, STATFLAG_NONAME, &base);
            if (failed(hr)) return hr;
        }
    }
    u64 position{};
    if (!add_seek_delta(base, delta, position)) return kArithmeticOverflow;
    if (position > state.extent) {
        return state.backing == WicBacking::Memory ? hresult::E_INVALIDARG : kValueOutOfRange;
    }
    if (output && m.write_u64(output, position).is_err()) return hresult::E_POINTER;
    state.position = position;
    return hresult::S_OK;
}

u32 region_transfer(ComCoreManager& mgr, Marshaler& m, WicStream& state,
                    u32 slot, GuestAddr buffer, u32 size, u32& done) {
    if (size == 0) return hresult::S_OK;
    constexpr auto max_seek = static_cast<u64>(std::numeric_limits<i64>::max());
    if (state.position > max_seek || state.offset > max_seek - state.position) {
        return kArithmeticOverflow;
    }
    const TaskScratch scratch(mgr, sizeof(u64) + sizeof(u32));
    if (!scratch.address) return hresult::E_OUTOFMEMORY;
    const auto saved = call_seek(mgr, m, state.delegate, 0, STREAM_SEEK_CUR, scratch.address);
    if (failed(saved)) return saved;
    const auto previous = m.read_u64(scratch.address);
    if (previous.is_err()) return hresult::E_POINTER;
    u32 hr = call_seek(mgr, m, state.delegate, state.offset + state.position, STREAM_SEEK_SET, 0);
    const auto transferred = scratch.address + sizeof(u64);
    if (!failed(hr)) {
        (void)m.write_u32(transferred, 0);
        const u64 args[]{state.delegate, buffer, size, transferred};
        hr = mgr.call_guest_slot(m, state.delegate, slot, args, std::size(args));
        if (!failed(hr)) done = m.read_u32(transferred).value_or(0);
    }
    const auto restored = call_seek(mgr, m, state.delegate, previous.value(), STREAM_SEEK_SET, 0);
    if (failed(hr)) return hr;
    if (failed(restored)) return restored;
    if (done > size) return hresult::E_FAIL;
    state.position += done;
    return hr;
}

u32 transfer(ComCoreManager& mgr, Marshaler& m, WicStream& state, u32 slot) {
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 requested = m.arg32(2);
    const GuestAddr output = m.arg_ptr(3);
    if (state.backing == WicBacking::Stream) {
        const u64 args[]{state.delegate, buffer, requested, output};
        return mgr.call_guest_slot(m, state.delegate, slot, args, std::size(args));
    }
    const bool writing = slot == IStream_Write;
    if (!buffer && requested) return hresult::E_INVALIDARG;
    u32 done = 0;
    u32 hr = hresult::S_OK;
    if (state.backing == WicBacking::File) {
        if ((state.access & (writing ? GENERIC_WRITE : GENERIC_READ)) == 0) {
            return hresult::E_ACCESSDENIED;
        }
        const PreserveLastError preserve;
        if (requested && !(writing ? state.files->write_file(state.file, buffer, requested, 0, &done)
                                    : state.files->read_file(state.file, buffer, requested, 0, &done))) {
            return from_last_error();
        }
    } else {
        const auto remaining = state.extent - state.position;
        const auto limit = static_cast<u32>(std::min<u64>(remaining, requested));
        if (state.backing == WicBacking::Memory) {
            if (writing && requested > remaining) return kMediumFull;
            const auto at = state.memory + state.position;
            if (!copy_guest_bytes(m.memory(), writing ? at : buffer, writing ? buffer : at, limit)) {
                return hresult::E_POINTER;
            }
            done = limit;
            state.position += done;
        } else {
            hr = region_transfer(mgr, m, state, slot, buffer, limit, done);
            if (failed(hr)) return hr;
        }
    }
    if (output && m.write_u32(output, done).is_err()) return hresult::E_POINTER;
    return hr;
}

u32 stat(ComCoreManager& mgr, Marshaler& m, WicStream& state) {
    const auto output = m.arg_ptr(1);
    const auto flags = m.arg32(2);
    if (state.delegate) return delegate_stat(mgr, m, state, output, flags);
    if (!output) return hresult::E_INVALIDARG;
    u64 size = state.extent;
    if (state.backing == WicBacking::File) {
        const PreserveLastError preserve;
        const auto file_length = state.files->get_file_size64(state.file);
        if (!file_length) return from_last_error();
        size = *file_length;
    }
    std::array<Byte, StatSize64> bytes{};
    const bool wide = m.cpu_is_64bit();
    const auto type_offset = wide ? offsetof(GuestStatStg<u64>, type)
                                  : offsetof(GuestStatStg<u32>, type);
    std::memcpy(bytes.data() + type_offset, &kStreamType, sizeof(kStreamType));
    std::memcpy(bytes.data() + (wide ? StatSizeOffset64 : StatSizeOffset32), &size, sizeof(size));
    return m.memory().write_bytes(output, bytes.data(), wide ? StatSize64 : StatSize32).is_ok()
        ? hresult::S_OK : hresult::E_POINTER;
}

u32 commit(ComCoreManager& mgr, Marshaler& m, WicStream& state) {
    if (state.delegate) {
        const u64 args[]{state.delegate, m.arg32(1)};
        return mgr.call_guest_slot(m, state.delegate, IStream_Commit, args, std::size(args));
    }
    if (state.backing == WicBacking::File && (state.access & GENERIC_WRITE) != 0) {
        const PreserveLastError preserve;
        const auto flush = state.files->vfs().flush(state.files->vfs_handle_for(state.file));
        if (flush.is_err()) return hresult::E_FAIL;
    }
    return hresult::S_OK;
}

u32 stream_method(ComCoreManager& mgr, Marshaler& m, u32 slot) {
    // Windows returns E_NOTIMPL for the inherited methods below even on a
    // stream backed by another IStream. Their outputs stay untouched.
    switch (slot) {
    case IStream_SetSize:
    case IStream_CopyTo:
    case IStream_Revert:
    case IStream_LockRegion:
    case IStream_UnlockRegion:
    case IStream_Clone:
        return hresult::E_NOTIMPL;
    default:
        break;
    }
    auto stream = find_wic_stream(mgr, m.arg_ptr(0));
    if (!stream) return hresult::E_INVALIDARG;
    std::lock_guard lock(stream->mutex);
    if (slot >= kInitStream) return initialize_stream(mgr, m, *stream, slot);
    if (stream->backing == WicBacking::Uninitialized) return kNotInitialized;
    switch (slot) {
    case IStream_Read:
    case IStream_Write:
        return transfer(mgr, m, *stream, slot);
    case IStream_Seek:
        return seek(mgr, m, *stream);
    case IStream_Commit:
        return commit(mgr, m, *stream);
    case IStream_Stat:
        return stat(mgr, m, *stream);
    default:
        return hresult::E_NOTIMPL;
    }
}

} // namespace

void append_wic_stream_thunks(DllExports& exports, ComCoreManager& mgr) {
    // x86 stack words: by-value LARGE_INTEGER and ULARGE_INTEGER use two.
    constexpr std::array<u16, kWicStreamMethodNames.size()> stack_words{
        3, 1, 1, 4, 4, 5, 3, 6, 2, 1, 6, 6, 3, 2, 2, 3, 3, 6};
    for (u32 slot = IStream_Read; slot < kWicStreamMethodNames.size(); ++slot) {
        exports.entries.push_back({std::string(kWicStreamMethodNames[slot]), 0,
            [&mgr, slot](Marshaler& m) { m.set_return(stream_method(mgr, m, slot)); },
            static_cast<u16>(stack_words[slot] * sizeof(u32))});
    }
}

} // namespace vitreo::winapi::ole32
