// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d11_capture.hpp
/// @brief DIAGNOSTIC: capture a stretch of a guest's deferred-context command
///        lists, with every object they name, for offline replay.
///
/// Two marker files (a launcher-started guest does not reliably inherit
/// environment variables):
///
///   /tmp/vitreo-d3d11-capture-<host process name>, or
///   /tmp/vitreo-d3d11-capture for every process
///       present when the process creates its first D3D11 device: the process
///       keeps a creation journal -- the arguments of every successful
///       ID3D11Device create call (descriptions, bytecode, input-layout
///       elements, buffer initial data up to kMaxInitialData) -- so the
///       objects a later list names can be recreated.
///   /tmp/vitreo-d3d11-capture-now
///       seen (polled at most every 250 ms from FinishCommandList, so only a
///       process recording deferred lists takes it) by a journaling process: the command lists finished during the next
///       kCaptureWindowMs, and the immediate-context ExecuteCommandLists of
///       them, are written to /tmp/vitreo-d3d11-capture.<pid>.bin. The marker
///       is then removed, so one touch takes one capture.
///
/// tests/winapi/d3d11/test_d3d11_capture_replay.cpp replays a capture
/// (DISABLED_ReplayCapture, VITREO_REPLAY_FILE=<path>).
///
/// The file is little-endian:
///   "VTD3CAP1" u32 version u32 is_64bit
///   u32 object_count, objects   (resources first, then by creation order)
///   u32 list_count, lists       (in FinishCommandList order)
///   u32 execute_count, executes (immediate ExecuteCommandList order)
/// with
///   object  = u64 address, u16 slot, u8 arg_count, u64 args[arg_count],
///             u32 blob_count, blobs
///   blob    = u32 bytes, bytes
///   list    = u64 list, u64 context, u64 thread, u32 restore,
///             u32 has_initial_state, u32 call_count, calls,
///             u32 chunk_count, chunks
///   call    = u16 slot, u8 arg_count, u64 args[10], u32 xmm[4]
///   chunk   = u64 base, blob
///   execute = u64 context, u64 list, u32 restore
/// An object's args are its create call's arguments after `This`: a pointer
/// argument holds (blob index + 1), or 0 for NULL; an object argument holds
/// the original address of an object in the file; the out pointer holds 0.

#include <vitreo/types.hpp>

#include <array>
#include <string>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}  // namespace vitreo

namespace vitreo::winapi::inline d3d11::capture {

inline constexpr u32 kVersion = 1;
inline constexpr u32 kCaptureWindowMs = 250;
inline constexpr usize kMaxInitialData = usize{16} << 20;

/// How one create-call argument is journaled and replayed.
enum class ArgRole : u8 {
    Scalar,       ///< the value itself
    Object,       ///< an object the call takes (a view's resource)
    Out,          ///< the out pointer: recorded as 0
    Null,         ///< not journaled; replayed as NULL (class linkage, ...)
    Desc,         ///< a description of desc_bytes (desc_fallback if unreadable)
    BufferInit,   ///< D3D11_SUBRESOURCE_DATA of a buffer: its pSysMem bytes
    Elements,     ///< D3D11_INPUT_ELEMENT_DESC[count arg]: raw, then names
    Bytecode,     ///< bytes of the length argument
};

struct CreateSchema {
    u8 arg_count{0};
    std::array<ArgRole, 10> roles{};
    u32 desc_bytes{0};
    u32 desc_fallback{0};
    /// Elements: the count argument (0-based argument number after `This`).
    /// Bytecode takes its length from the argument after the pointer.
    u8 size_arg{0};
    u8 out_arg{0};
};

/// The schema of an ID3D11Device create slot, or nullptr.
[[nodiscard]] const CreateSchema* create_schema(usize slot);

struct Object {
    u64 address{0};
    u16 slot{0};
    u8 arg_count{0};
    std::array<u64, 10> args{};
    std::vector<std::vector<u8>> blobs;
    u64 sequence{0};
};

struct Call {
    u16 slot{0};
    u8 arg_count{0};
    std::array<u64, 10> args{};
    std::array<u32, 4> xmm{};
};

struct Chunk {
    u64 base{0};
    std::vector<u8> bytes;
};

struct List {
    u64 list{0};
    u64 context{0};
    u64 thread{0};
    u32 restore{0};
    u32 has_initial_state{0};
    std::vector<Call> calls;
    std::vector<Chunk> chunks;
    /// Not written: the objects the recording held, for the closure.
    std::vector<u64> held;
};

struct Execute {
    u64 context{0};
    u64 list{0};
    u32 restore{0};
};

struct File {
    u32 is_64bit{0};
    std::vector<Object> objects;
    std::vector<List> lists;
    std::vector<Execute> executes;
};

/// The journal is on in this process (the per-process marker existed when
/// this was first asked). Cheap after the first call.
[[nodiscard]] bool journaling();

/// After a successful create on @p slot (return value S_OK): journal it.
void note_create(Marshaler& m, usize slot, GuestMemory& memory, bool is_64bit);

/// Whether a capture window is open now (polls the -now marker at most every
/// 250 ms while journaling). Call from FinishCommandList.
[[nodiscard]] bool capturing();
/// Whether a capture window is open, without polling.
[[nodiscard]] bool capture_open();

/// A finished list, during a window. @p synthesize describes an object the
/// journal lacks (a swap chain's buffer): it returns false when it cannot.
using Synthesize = bool (*)(void* user, u64 address, Object& out);
void note_list(List list, Synthesize synthesize, void* user);
/// An immediate-context ExecuteCommandList, during a window.
void note_execute(u64 context, u64 list, u32 restore);

/// Tests: journal from now on, open a window at once that only
/// write_for_test closes, and write it to @p path.
void begin_for_test(const std::string& path);
/// Tests: write the open window now.
void write_for_test();

/// Read @p path; false (and @p error) on a malformed file.
[[nodiscard]] bool read_file(const std::string& path, File& out,
                             std::string& error);

}  // namespace vitreo::winapi::d3d11::capture
