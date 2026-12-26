// SPDX-License-Identifier: LGPL-2.1-only
/// @file storage_lockbytes.cpp
/// @brief StgCreateDocfileOnILockBytes / StgOpenStorageOnILockBytes: a
///        compound file kept in a caller's ILockBytes byte array.
///
/// Contract: Learn (coml2api.h) and tools/oracle_probe/
/// ole_moniker_storage_date_probe.c, measured in
/// tests/oracle_data/ole_moniker_storage_date_probe{32,64}.expected:
///  - a NULL ILockBytes or ppstgOpen is STG_E_INVALIDPOINTER, reserved != 0
///    STG_E_INVALIDPARAMETER, a refused grfMode STG_E_INVALIDFLAG (the
///    "mode" matrix), STGM_DELETEONRELEASE STG_E_INVALIDFUNCTION, a non-NULL
///    snbExclude STG_E_ACCESSDENIED; *ppstgOpen is NULL after every failure;
///  - create without STGM_CREATE is STG_E_FILEALREADYEXISTS for any array,
///    empty or not; with it the array is replaced by an empty compound file
///    at once (transacted too);
///  - open of an array that is not a compound file (empty, junk, truncated)
///    is STG_E_FILEALREADYEXISTS;
///  - a direct-mode root writes its changes back on final Release; a
///    transacted root's uncommitted changes are discarded.
/// The ILockBytes is held (AddRef) until the root storage's final Release.

#include "storage.hpp"
#include "com_core.hpp"

#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>

namespace vitreo::winapi::inline ole32 {

namespace {

// ILockBytes vtable slots (objidl.h ILockBytesVtbl).
constexpr u32 kReadAt = 3;
constexpr u32 kWriteAt = 4;
constexpr u32 kFlush = 5;
constexpr u32 kSetSize = 6;
constexpr u32 kStat = 9;
constexpr u32 STATFLAG_NONAME = 1;
constexpr u32 kChunk = 1u << 20;

void unimplemented_once(const char* what) {
    static std::mutex lock;
    static std::vector<std::string> seen;
    std::lock_guard guard(lock);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!%s\n", what);
}

/// The offset argument(s) of an ILockBytes method: one 64-bit register on
/// x64, two stack slots (low, high) on x86.
void push_offset(std::vector<u64>& args, u64 offset, bool is64) {
    if (is64) {
        args.push_back(offset);
    } else {
        args.push_back(offset & 0xFFFFFFFFu);
        args.push_back(offset >> 32);
    }
}

} // namespace

u32 StorageManager::validate_root_mode(u32 mode, bool create) {
    using namespace stgm;
    constexpr u32 known = ACCESS_MASK | SHARE_MASK | CREATE | CONVERT | TRANSACTED | PRIORITY | NOSCRATCH |
                          NOSNAPSHOT | DIRECT_SWMR | DELETEONRELEASE | SIMPLE;
    if ((mode & ~known) != 0) return stg_error::E_INVALIDFLAG;
    const u32 access = mode & ACCESS_MASK;
    const u32 share = mode & SHARE_MASK;
    if (access == ACCESS_MASK || share > SHARE_DENY_NONE) return stg_error::E_INVALIDFLAG;
    if ((mode & CONVERT) != 0) return stg_error::E_INVALIDFLAG;
    if (!create && (mode & CREATE) != 0) return stg_error::E_INVALIDFLAG;
    const bool transacted = (mode & TRANSACTED) != 0;
    if (!transacted && (mode & (NOSCRATCH | NOSNAPSHOT)) != 0) return stg_error::E_INVALIDFLAG;
    if (transacted && (mode & (PRIORITY | DIRECT_SWMR | SIMPLE)) != 0) return stg_error::E_INVALIDFLAG;
    bool valid = false;
    if ((mode & PRIORITY) != 0) {
        // Any sharing, reading only.
        valid = access == READ && (mode & (DIRECT_SWMR | SIMPLE)) == 0;
    } else if (transacted) {
        valid = true;
        if ((mode & NOSCRATCH) != 0 && access == READ) valid = false;
        if ((mode & NOSNAPSHOT) != 0 && (create || share == SHARE_DENY_WRITE || share == SHARE_EXCLUSIVE))
            valid = false;
    } else if ((mode & DIRECT_SWMR) != 0) {
        valid = (access == READ && (share == SHARE_DENY_NONE || share == SHARE_DENY_WRITE || share == SHARE_EXCLUSIVE)) ||
                (access != READ && (share == SHARE_DENY_WRITE || share == SHARE_EXCLUSIVE));
    } else {
        valid = (access == READ && (share == SHARE_DENY_WRITE || share == SHARE_EXCLUSIVE)) ||
                (access != READ && share == SHARE_EXCLUSIVE);
    }
    if (!valid) return stg_error::E_INVALIDFLAG;
    if ((mode & DELETEONRELEASE) != 0) return stg_error::E_INVALIDFUNCTION;
    return stg_error::S_OK;
}

u32 StorageManager::read_lockbytes(Marshaler& m, GuestAddr lockbytes, std::vector<u8>& out) {
    out.clear();
    if (m_com == nullptr) return stg_error::E_INSUFFICIENTMEMORY;
    const bool is64 = m.cpu_is_64bit();
    // STATSTG: cbSize (ULARGE_INTEGER) at 8 (x86) / 16 (x64); 80 bytes at most.
    const GuestAddr stat = m_com->co_task_mem_alloc_guest(96);
    if (stat == 0) return stg_error::E_INSUFFICIENTMEMORY;
    {
        const u64 args[3] = {lockbytes, stat, STATFLAG_NONAME};
        const u32 hr = m_com->call_guest_slot(m, lockbytes, kStat, args, 3);
        if ((hr & 0x80000000u) != 0) {
            m_com->co_task_mem_free_guest(stat);
            return hr;
        }
    }
    const u64 size = m.memory().read_u64(stat + (is64 ? 16u : 8u)).value_or(0);
    m_com->co_task_mem_free_guest(stat);
    if (size > 0x7FFFFFFFull) return stg_error::E_INSUFFICIENTMEMORY;
    if (size == 0) return stg_error::S_OK;
    const u32 chunk = static_cast<u32>(std::min<u64>(size, kChunk));
    const GuestAddr buffer = m_com->co_task_mem_alloc_guest(chunk + 8u);
    if (buffer == 0) return stg_error::E_INSUFFICIENTMEMORY;
    const GuestAddr got_ptr = buffer + chunk;
    out.reserve(static_cast<usize>(size));
    u32 result = stg_error::S_OK;
    for (u64 offset = 0; offset < size;) {
        const u32 want = static_cast<u32>(std::min<u64>(chunk, size - offset));
        (void)m.write_u32(got_ptr, 0);
        std::vector<u64> args{lockbytes};
        push_offset(args, offset, is64);
        args.push_back(buffer);
        args.push_back(want);
        args.push_back(got_ptr);
        const u32 hr = m_com->call_guest_slot(m, lockbytes, kReadAt, args.data(), args.size());
        if ((hr & 0x80000000u) != 0) {
            result = hr;
            break;
        }
        const u32 got = std::min(m.read_u32(got_ptr).value_or(0), want);
        if (got == 0) break;
        const usize at = out.size();
        out.resize(at + got);
        (void)m.memory().read_bytes(buffer, out.data() + at, got);
        offset += got;
    }
    m_com->co_task_mem_free_guest(buffer);
    return result;
}

u32 StorageManager::write_lockbytes(Marshaler& m, GuestAddr lockbytes, const std::vector<u8>& image) {
    if (m_com == nullptr) return stg_error::E_INSUFFICIENTMEMORY;
    const bool is64 = m.cpu_is_64bit();
    const u32 chunk = static_cast<u32>(std::min<usize>(std::max<usize>(image.size(), 1), kChunk));
    const GuestAddr buffer = m_com->co_task_mem_alloc_guest(chunk + 8u);
    if (buffer == 0) return stg_error::E_INSUFFICIENTMEMORY;
    const GuestAddr written_ptr = buffer + chunk;
    u32 result = stg_error::S_OK;
    for (usize offset = 0; offset < image.size();) {
        const u32 count = static_cast<u32>(std::min<usize>(chunk, image.size() - offset));
        (void)m.memory().write_bytes(buffer, image.data() + offset, count);
        (void)m.write_u32(written_ptr, 0);
        std::vector<u64> args{lockbytes};
        push_offset(args, offset, is64);
        args.push_back(buffer);
        args.push_back(count);
        args.push_back(written_ptr);
        const u32 hr = m_com->call_guest_slot(m, lockbytes, kWriteAt, args.data(), args.size());
        const u32 written = m.read_u32(written_ptr).value_or(0);
        if ((hr & 0x80000000u) != 0 || written == 0) {
            result = (hr & 0x80000000u) != 0 ? hr : stg_error::E_WRITEFAULT;
            break;
        }
        offset += std::min(written, count);
    }
    m_com->co_task_mem_free_guest(buffer);
    if (result != stg_error::S_OK) return result;
    {
        std::vector<u64> args{lockbytes};
        push_offset(args, image.size(), is64);
        const u32 hr = m_com->call_guest_slot(m, lockbytes, kSetSize, args.data(), args.size());
        if ((hr & 0x80000000u) != 0) return hr;
    }
    const u64 args[1] = {lockbytes};
    const u32 hr = m_com->call_guest_slot(m, lockbytes, kFlush, args, 1);
    return (hr & 0x80000000u) != 0 ? hr : stg_error::S_OK;
}

u32 StorageManager::stg_create_docfile_on_ilockbytes(Marshaler& m) {
    const GuestAddr lockbytes = m.arg_ptr(0);
    const u32 mode = m.arg32(1);
    const u32 reserved = m.arg32(2);
    const GuestAddr out_ptr = m.arg_ptr(3);
    if (out_ptr == 0) return stg_error::E_INVALIDPOINTER;
    (void)m.write_ptr(out_ptr, 0);
    if (lockbytes == 0) return stg_error::E_INVALIDPOINTER;
    if (reserved != 0) return stg_error::E_INVALIDPARAMETER;
    if (const u32 hr = validate_root_mode(mode, true); hr != stg_error::S_OK) return hr;
    if ((mode & stgm::CREATE) == 0) return stg_error::E_FILEALREADYEXISTS;
    if ((mode & stgm::SIMPLE) != 0) {
        unimplemented_once("StgCreateDocfileOnILockBytes: STGM_SIMPLE (simple-mode restrictions)");
        return stg_error::E_INVALIDFLAG;
    }

    auto doc = std::make_shared<DocFile>();
    doc->mode = mode;
    doc->root = std::make_shared<StorageNode>();
    doc->root->is_storage = true;
    doc->root->name = "Root Entry";
    doc->lockbytes = lockbytes;
    // The array holds an empty compound file from the start.
    if (const u32 hr = write_lockbytes(m, lockbytes, serialize_compound_file(*doc->root)); hr != stg_error::S_OK)
        return hr;
    const GuestAddr object = create_storage_object(m, doc, doc->root, mode);
    if (object == 0) return stg_error::E_INSUFFICIENTMEMORY;
    (void)m_com->guest_iunknown_addref(m, lockbytes);
    if (m.write_ptr(out_ptr, object).is_err()) return stg_error::E_INVALIDPOINTER;
    return stg_error::S_OK;
}

u32 StorageManager::stg_open_storage_on_ilockbytes(Marshaler& m) {
    const GuestAddr lockbytes = m.arg_ptr(0);
    const GuestAddr priority = m.arg_ptr(1);
    const u32 mode = m.arg32(2);
    const GuestAddr exclude = m.arg_ptr(3);
    const u32 reserved = m.arg32(4);
    const GuestAddr out_ptr = m.arg_ptr(5);
    if (out_ptr == 0) return stg_error::E_INVALIDPOINTER;
    (void)m.write_ptr(out_ptr, 0);
    if (lockbytes == 0) return stg_error::E_INVALIDPOINTER;
    if (reserved != 0) return stg_error::E_INVALIDPARAMETER;
    if (const u32 hr = validate_root_mode(mode, false); hr != stg_error::S_OK) return hr;
    if (exclude != 0) return stg_error::E_ACCESSDENIED;
    if (priority != 0) {
        unimplemented_once("StgOpenStorageOnILockBytes: pstgPriority (reopening a priority-mode storage)");
        return stg_error::E_INVALIDPARAMETER;
    }
    if ((mode & stgm::SIMPLE) != 0) {
        unimplemented_once("StgOpenStorageOnILockBytes: STGM_SIMPLE (simple-mode restrictions)");
        return stg_error::E_INVALIDFLAG;
    }
    if (m_com == nullptr) return stg_error::E_INSUFFICIENTMEMORY;

    std::vector<u8> image;
    if (const u32 hr = read_lockbytes(m, lockbytes, image); hr != stg_error::S_OK) return hr;
    auto root = parse_compound_file(std::span<const u8>(image.data(), image.size()));
    if (root == nullptr) return stg_error::E_FILEALREADYEXISTS;

    auto doc = std::make_shared<DocFile>();
    doc->mode = mode;
    doc->root = std::move(root);
    doc->lockbytes = lockbytes;
    const GuestAddr object = create_storage_object(m, doc, doc->root, mode);
    if (object == 0) return stg_error::E_INSUFFICIENTMEMORY;
    (void)m_com->guest_iunknown_addref(m, lockbytes);
    if (m.write_ptr(out_ptr, object).is_err()) return stg_error::E_INVALIDPOINTER;
    return stg_error::S_OK;
}

} // namespace vitreo::winapi::ole32
