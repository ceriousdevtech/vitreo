// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo -- avifil32.dll export table and COM method thunks.
//
// Names and ordinals: avifil32.dll's export table (x86 and x64 agree; the
// "avi export" lines of tools/oracle_probe/avifil32_probe*.expected). x86
// argument bytes: libavifil32.a (tools/oracle_probe/avifil32_importlib32.txt);
// AVISave / AVISaveA / AVISaveW are CDECL (variadic).

#include "winapi/media/avifil32/avifil32.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/media/avifil32/avifil32_contract.hpp"

#include <cstdio>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline avifil32 {

namespace {

void unimplemented_once(const char* api, const char* what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    {
        std::lock_guard lock(mutex);
        if (!seen.insert(api).second) return;
    }
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED avifil32!%s: %s\n", api, what);
}

struct ExportSpec {
    const char* name;
    u16 ordinal;
    u16 stdcall_bytes;
};

// avifil32.dll exports 1..76 (73..76 are the IID data exports, registered
// by the DLL registry as data).
constexpr ExportSpec kExports[] = {
    {"AVIBuildFilter", 1, 12},          {"AVIBuildFilterA", 2, 12},
    {"AVIBuildFilterW", 3, 12},         {"AVIClearClipboard", 4, 0},
    {"AVIFileAddRef", 5, 4},            {"AVIFileCreateStream", 6, 12},
    {"AVIFileCreateStreamA", 7, 12},    {"AVIFileCreateStreamW", 8, 12},
    {"AVIFileEndRecord", 9, 4},         {"AVIFileExit", 10, 0},
    {"AVIFileGetStream", 11, 16},       {"AVIFileInfo", 12, 12},
    {"AVIFileInfoA", 13, 12},           {"AVIFileInfoW", 14, 12},
    {"AVIFileInit", 15, 0},             {"AVIFileOpen", 16, 16},
    {"AVIFileOpenA", 17, 16},           {"AVIFileOpenW", 18, 16},
    {"AVIFileReadData", 19, 16},        {"AVIFileRelease", 20, 4},
    {"AVIFileWriteData", 21, 16},       {"AVIGetFromClipboard", 22, 4},
    {"AVIMakeCompressedStream", 23, 16}, {"AVIMakeFileFromStreams", 24, 12},
    {"AVIMakeStreamFromClipboard", 25, 12}, {"AVIPutFileOnClipboard", 26, 4},
    {"AVISave", 27, 0},                 {"AVISaveA", 28, 0},
    {"AVISaveOptions", 29, 20},         {"AVISaveOptionsFree", 30, 8},
    {"AVISaveV", 31, 24},               {"AVISaveVA", 32, 24},
    {"AVISaveVW", 33, 24},              {"AVISaveW", 34, 0},
    {"AVIStreamAddRef", 35, 4},         {"AVIStreamBeginStreaming", 36, 16},
    {"AVIStreamCreate", 37, 16},        {"AVIStreamEndStreaming", 38, 4},
    {"AVIStreamFindSample", 39, 12},    {"AVIStreamGetFrame", 40, 8},
    {"AVIStreamGetFrameClose", 41, 4},  {"AVIStreamGetFrameOpen", 42, 8},
    {"AVIStreamInfo", 43, 12},          {"AVIStreamInfoA", 44, 12},
    {"AVIStreamInfoW", 45, 12},         {"AVIStreamLength", 46, 4},
    {"AVIStreamOpenFromFile", 47, 24},  {"AVIStreamOpenFromFileA", 48, 24},
    {"AVIStreamOpenFromFileW", 49, 24}, {"AVIStreamRead", 50, 28},
    {"AVIStreamReadData", 51, 16},      {"AVIStreamReadFormat", 52, 16},
    {"AVIStreamRelease", 53, 4},        {"AVIStreamSampleToTime", 54, 8},
    {"AVIStreamSetFormat", 55, 16},     {"AVIStreamStart", 56, 4},
    {"AVIStreamTimeToSample", 57, 8},   {"AVIStreamWrite", 58, 32},
    {"AVIStreamWriteData", 59, 16},     {"CreateEditableStream", 60, 8},
    {"DllCanUnloadNow", 61, 0},         {"DllGetClassObject", 62, 12},
    {"EditStreamClone", 63, 8},         {"EditStreamCopy", 64, 16},
    {"EditStreamCut", 65, 16},          {"EditStreamPaste", 66, 24},
    {"EditStreamSetInfo", 67, 12},      {"EditStreamSetInfoA", 68, 12},
    {"EditStreamSetInfoW", 69, 12},     {"EditStreamSetName", 70, 8},
    {"EditStreamSetNameA", 71, 8},      {"EditStreamSetNameW", 72, 8},
};

constexpr const ExportSpec* spec_of(std::string_view name) {
    for (const auto& e : kExports) {
        if (std::string_view(e.name) == name) return &e;
    }
    return nullptr;
}

i32 i32_arg(Marshaler& m, usize i) { return static_cast<i32>(m.arg32(i)); }

// ---- flat exports ------------------------------------------------------------

template <bool wide>
void avifil32_AVIFileOpen(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_open(m, m.arg_ptr(0), m.arg_ptr(1), wide, m.arg32(2),
                               m.arg_ptr(3)));
}

template <bool wide>
void avifil32_AVIStreamOpenFromFile(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_open_from_file(m, m.arg_ptr(0), m.arg_ptr(1), wide,
                                           m.arg32(2), i32_arg(m, 3), m.arg32(4),
                                           m.arg_ptr(5)));
}

void avifil32_AddRef(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.add_ref(m, m.arg_ptr(0)));
}

void avifil32_Release(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.release(m, m.arg_ptr(0)));
}

template <bool wide>
void avifil32_AVIFileInfo(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.flat_file_info(m, m.arg_ptr(0), m.arg_ptr(1), i32_arg(m, 2), wide));
}

template <bool wide>
void avifil32_AVIStreamInfo(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.flat_stream_info(m, m.arg_ptr(0), m.arg_ptr(1), i32_arg(m, 2), wide));
}

template <bool wide>
void avifil32_AVIFileCreateStream(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.flat_file_create_stream(m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2),
                                             wide));
}

// Flat exports that are one vtable call (Windows shares their code: the
// RVA of AVIFileReadData is AVIStreamSetFormat's, and so on).
template <u32 slot, usize nargs>
void avifil32_slot_call(Marshaler& m, Avifil32Manager& mgr) {
    u64 a[6] = {};
    for (usize i = 0; i < nargs; ++i) a[i] = m.arg(1 + i);
    const GuestAddr self = m.arg_ptr(0);
    u64 r = 0;
    switch (nargs) {
    case 0: r = mgr.call_slot(m, self, slot, {}); break;
    case 1: r = mgr.call_slot(m, self, slot, {a[0]}); break;
    case 2: r = mgr.call_slot(m, self, slot, {a[0], a[1]}); break;
    case 3: r = mgr.call_slot(m, self, slot, {a[0], a[1], a[2]}); break;
    case 6: r = mgr.call_slot(m, self, slot, {a[0], a[1], a[2], a[3], a[4], a[5]}); break;
    case 7: break;
    }
    m.set_return(r);
}

void avifil32_AVIStreamWrite(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.call_slot(m, m.arg_ptr(0), Avifil32Manager::kStreamWrite,
                               {m.arg(1), m.arg(2), m.arg(3), m.arg(4), m.arg(5), m.arg(6),
                                m.arg(7)}));
}

void avifil32_AVIStreamStart(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(static_cast<u32>(mgr.stream_start(m, m.arg_ptr(0))));
}

void avifil32_AVIStreamLength(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(static_cast<u32>(mgr.stream_length(m, m.arg_ptr(0))));
}

void avifil32_AVIStreamSampleToTime(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(static_cast<u32>(mgr.sample_to_time(m, m.arg_ptr(0), i32_arg(m, 1))));
}

void avifil32_AVIStreamTimeToSample(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(static_cast<u32>(mgr.time_to_sample(m, m.arg_ptr(0), i32_arg(m, 1))));
}

void avifil32_AVIStreamBeginStreaming(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.begin_streaming(m, m.arg_ptr(0), i32_arg(m, 1), i32_arg(m, 2),
                                     i32_arg(m, 3)));
}

void avifil32_AVIStreamEndStreaming(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.end_streaming(m, m.arg_ptr(0)));
}

void avifil32_AVIStreamGetFrameOpen(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.get_frame_open(m, m.arg_ptr(0), m.arg_ptr(1)));
}

void avifil32_AVIStreamGetFrame(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.flat_get_frame(m, m.arg_ptr(0), i32_arg(m, 1)));
}

void avifil32_AVIStreamGetFrameClose(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.get_frame_close(m, m.arg_ptr(0)));
}

// AVIStreamCreate creates the handler class named by pclsidHandler; with
// none there is no class (REGDB_E_CLASSNOTREG, *ppavi untouched, measured).
void avifil32_AVIStreamCreate(Marshaler& m) {
    if (m.arg_ptr(3) != 0) {
        unimplemented_once("AVIStreamCreate", "creating a stream handler class by CLSID");
    }
    m.set_return(REGDB_E_CLASSNOTREG);
}

void avifil32_DllCanUnloadNow(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.dll_can_unload_now());
}

void avifil32_DllGetClassObject(Marshaler& m) {
    unimplemented_once("DllGetClassObject", "AVIFile handler class factories");
    if (m.arg_ptr(2) != 0) (void)m.write_ptr(m.arg_ptr(2), 0);
    m.set_return(CLASS_E_CLASSNOTAVAILABLE);
}

// Not implemented: write side, editing, clipboard, compression options.
struct Refused {
    const char* name;
    u32 result;
    int out_arg; ///< pointer argument to NULL on failure, or -1
    const char* what;
};
constexpr Refused kRefused[] = {
    {"AVIBuildFilter", AVIERR_ERROR, -1, "file-type filter strings"},
    {"AVIBuildFilterA", AVIERR_ERROR, -1, "file-type filter strings"},
    {"AVIBuildFilterW", AVIERR_ERROR, -1, "file-type filter strings"},
    {"AVIClearClipboard", AVIERR_UNSUPPORTED, -1, "the AVI clipboard"},
    {"AVIGetFromClipboard", AVIERR_UNSUPPORTED, 0, "the AVI clipboard"},
    {"AVIMakeStreamFromClipboard", AVIERR_UNSUPPORTED, 2, "the AVI clipboard"},
    {"AVIPutFileOnClipboard", AVIERR_UNSUPPORTED, -1, "the AVI clipboard"},
    {"AVIMakeCompressedStream", AVIERR_UNSUPPORTED, 0, "compressing streams"},
    {"AVIMakeFileFromStreams", AVIERR_UNSUPPORTED, 0, "files built from streams"},
    {"AVISave", AVIERR_UNSUPPORTED, -1, "writing AVI files"},
    {"AVISaveA", AVIERR_UNSUPPORTED, -1, "writing AVI files"},
    {"AVISaveW", AVIERR_UNSUPPORTED, -1, "writing AVI files"},
    {"AVISaveV", AVIERR_UNSUPPORTED, -1, "writing AVI files"},
    {"AVISaveVA", AVIERR_UNSUPPORTED, -1, "writing AVI files"},
    {"AVISaveVW", AVIERR_UNSUPPORTED, -1, "writing AVI files"},
    {"AVISaveOptions", 0, -1, "the compression options dialog"},
    {"AVISaveOptionsFree", AVIERR_UNSUPPORTED, -1, "compression options"},
    {"CreateEditableStream", AVIERR_UNSUPPORTED, 0, "editable streams"},
    {"EditStreamClone", AVIERR_UNSUPPORTED, 1, "editable streams"},
    {"EditStreamCopy", AVIERR_UNSUPPORTED, 3, "editable streams"},
    {"EditStreamCut", AVIERR_UNSUPPORTED, 3, "editable streams"},
    {"EditStreamPaste", AVIERR_UNSUPPORTED, -1, "editable streams"},
    {"EditStreamSetInfo", AVIERR_UNSUPPORTED, -1, "editable streams"},
    {"EditStreamSetInfoA", AVIERR_UNSUPPORTED, -1, "editable streams"},
    {"EditStreamSetInfoW", AVIERR_UNSUPPORTED, -1, "editable streams"},
    {"EditStreamSetName", AVIERR_UNSUPPORTED, -1, "editable streams"},
    {"EditStreamSetNameA", AVIERR_UNSUPPORTED, -1, "editable streams"},
    {"EditStreamSetNameW", AVIERR_UNSUPPORTED, -1, "editable streams"},
};

/// The refused export kRefused[index].
template <usize index>
void avifil32_refused(Marshaler& m) {
    const Refused& r = kRefused[index];
    unimplemented_once(r.name, r.what);
    if (r.out_arg >= 0 && m.arg_ptr(static_cast<usize>(r.out_arg)) != 0) {
        (void)m.write_ptr(m.arg_ptr(static_cast<usize>(r.out_arg)), 0);
    }
    m.set_return(r.result);
}

// ---- COM method thunks (internal: reached only through vtables) --------------

void avifil32_AVI_QueryInterface(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.query_interface(m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2)));
}

void avifil32_AVI_AddRef(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.add_ref(m, m.arg_ptr(0)));
}

void avifil32_AVI_Release(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.release(m, m.arg_ptr(0)));
}

// IAVIFile
void avifil32_IAVIFile_Info(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_info(m, m.arg_ptr(0), m.arg_ptr(1), i32_arg(m, 2), true));
}

void avifil32_IAVIFile_GetStream(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_get_stream(m, m.arg_ptr(0), m.arg_ptr(1), m.arg32(2), i32_arg(m, 3)));
}

void avifil32_IAVIFile_CreateStream(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_create_stream(m, m.arg_ptr(0), m.arg_ptr(1)));
}

void avifil32_IAVIFile_WriteData(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_write_data(m.arg_ptr(0)));
}

void avifil32_IAVIFile_ReadData(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_read_data(m, m.arg_ptr(0), m.arg32(1), m.arg_ptr(2), m.arg_ptr(3)));
}

void avifil32_IAVIFile_EndRecord(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_end_record(m.arg_ptr(0)));
}

void avifil32_IAVIFile_DeleteStream(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.file_delete_stream(m.arg_ptr(0)));
}

// IPersistFile (+ IAVIPersistFile::Reserved1)
template <u32 slot>
void avifil32_IPersistFile_method(Marshaler& m, Avifil32Manager& mgr) {
    if (slot == Avifil32Manager::kPersistGetCurFile && m.arg_ptr(1) != 0) {
        (void)m.write_ptr(m.arg_ptr(1), 0);
    }
    m.set_return(mgr.persist_method(m.arg_ptr(0), slot));
}

// IAVIStream
void avifil32_IAVIStream_Create(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_create(m.arg_ptr(0)));
}

void avifil32_IAVIStream_Info(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_info(m, m.arg_ptr(0), m.arg_ptr(1), i32_arg(m, 2), true));
}

void avifil32_IAVIStream_FindSample(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(static_cast<u32>(mgr.stream_find_sample(m.arg_ptr(0), i32_arg(m, 1),
                                                         m.arg32(2))));
}

void avifil32_IAVIStream_ReadFormat(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_read_format(m, m.arg_ptr(0), i32_arg(m, 1), m.arg_ptr(2),
                                        m.arg_ptr(3)));
}

void avifil32_IAVIStream_Read(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_read(m, m.arg_ptr(0), i32_arg(m, 1), i32_arg(m, 2), m.arg_ptr(3),
                                 i32_arg(m, 4), m.arg_ptr(5), m.arg_ptr(6)));
}

void avifil32_IAVIStream_ReadData(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_read_data(m, m.arg_ptr(0), m.arg32(1), m.arg_ptr(2), m.arg_ptr(3)));
}

template <u32 slot>
void avifil32_IAVIStream_write_method(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.stream_write_method(m.arg_ptr(0), slot));
}

// IAVIStreaming / IGetFrame Begin and End
void avifil32_return_ok(Marshaler& m) { m.set_return(AVIERR_OK); }

// IGetFrame
void avifil32_IGetFrame_GetFrame(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.get_frame(m, m.arg_ptr(0), i32_arg(m, 1)));
}

void avifil32_IGetFrame_SetFormat(Marshaler& m, Avifil32Manager& mgr) {
    m.set_return(mgr.get_frame_set_format(m.arg_ptr(0)));
}

using Mgr = Avifil32Manager;

// Registration order is thunk-address order. Ordinals and stdcall bytes are
// kExports' (an export kExports lacks gets 0 and 0); the static_assert below
// keeps the two tables in agreement.
constexpr ExportRow<Mgr> kAvifil32Exports[] = {
    row<Mgr, &Mgr::file_init>("AVIFileInit", 15, 0),
    row<Mgr, &Mgr::file_exit>("AVIFileExit", 10, 0),
    row<Mgr, avifil32_AVIFileOpen<false>>("AVIFileOpen", 16, 16),
    row<Mgr, avifil32_AVIFileOpen<false>>("AVIFileOpenA", 17, 16),
    row<Mgr, avifil32_AVIFileOpen<true>>("AVIFileOpenW", 18, 16),
    row<Mgr, avifil32_AVIStreamOpenFromFile<false>>("AVIStreamOpenFromFile", 47, 24),
    row<Mgr, avifil32_AVIStreamOpenFromFile<false>>("AVIStreamOpenFromFileA", 48, 24),
    row<Mgr, avifil32_AVIStreamOpenFromFile<true>>("AVIStreamOpenFromFileW", 49, 24),
    row<Mgr, avifil32_AddRef>("AVIFileAddRef", 5, 4),
    row<Mgr, avifil32_AddRef>("AVIStreamAddRef", 35, 4),
    row<Mgr, avifil32_Release>("AVIFileRelease", 20, 4),
    row<Mgr, avifil32_Release>("AVIStreamRelease", 53, 4),
    row<Mgr, avifil32_AVIFileInfo<false>>("AVIFileInfo", 12, 12),
    row<Mgr, avifil32_AVIFileInfo<false>>("AVIFileInfoA", 13, 12),
    row<Mgr, avifil32_AVIFileInfo<true>>("AVIFileInfoW", 14, 12),
    row<Mgr, avifil32_AVIStreamInfo<false>>("AVIStreamInfo", 43, 12),
    row<Mgr, avifil32_AVIStreamInfo<false>>("AVIStreamInfoA", 44, 12),
    row<Mgr, avifil32_AVIStreamInfo<true>>("AVIStreamInfoW", 45, 12),
    row<Mgr, avifil32_AVIFileCreateStream<false>>("AVIFileCreateStream", 6, 12),
    row<Mgr, avifil32_AVIFileCreateStream<false>>("AVIFileCreateStreamA", 7, 12),
    row<Mgr, avifil32_AVIFileCreateStream<true>>("AVIFileCreateStreamW", 8, 12),
    row<Mgr, avifil32_slot_call<Mgr::kFileGetStream, 3>>("AVIFileGetStream", 11, 16),
    row<Mgr, avifil32_slot_call<Mgr::kFileReadData, 3>>("AVIFileReadData", 19, 16),
    row<Mgr, avifil32_slot_call<Mgr::kFileWriteData, 3>>("AVIFileWriteData", 21, 16),
    row<Mgr, avifil32_slot_call<Mgr::kFileEndRecord, 0>>("AVIFileEndRecord", 9, 4),
    row<Mgr, avifil32_slot_call<Mgr::kStreamFindSample, 2>>("AVIStreamFindSample", 39, 12),
    row<Mgr, avifil32_slot_call<Mgr::kStreamReadFormat, 3>>("AVIStreamReadFormat", 52, 16),
    row<Mgr, avifil32_slot_call<Mgr::kStreamSetFormat, 3>>("AVIStreamSetFormat", 55, 16),
    row<Mgr, avifil32_slot_call<Mgr::kStreamReadData, 3>>("AVIStreamReadData", 51, 16),
    row<Mgr, avifil32_slot_call<Mgr::kStreamWriteData, 3>>("AVIStreamWriteData", 59, 16),
    row<Mgr, avifil32_slot_call<Mgr::kStreamRead, 6>>("AVIStreamRead", 50, 28),
    row<Mgr, avifil32_AVIStreamWrite>("AVIStreamWrite", 58, 32),
    row<Mgr, avifil32_AVIStreamStart>("AVIStreamStart", 56, 4),
    row<Mgr, avifil32_AVIStreamLength>("AVIStreamLength", 46, 4),
    row<Mgr, avifil32_AVIStreamSampleToTime>("AVIStreamSampleToTime", 54, 8),
    row<Mgr, avifil32_AVIStreamTimeToSample>("AVIStreamTimeToSample", 57, 8),
    row<Mgr, avifil32_AVIStreamBeginStreaming>("AVIStreamBeginStreaming", 36, 16),
    row<Mgr, avifil32_AVIStreamEndStreaming>("AVIStreamEndStreaming", 38, 4),
    row<Mgr, avifil32_AVIStreamGetFrameOpen>("AVIStreamGetFrameOpen", 42, 8),
    row<Mgr, avifil32_AVIStreamGetFrame>("AVIStreamGetFrame", 40, 8),
    row<Mgr, avifil32_AVIStreamGetFrameClose>("AVIStreamGetFrameClose", 41, 4),
    row<Mgr, avifil32_AVIStreamCreate>("AVIStreamCreate", 37, 16),
    row<Mgr, avifil32_DllCanUnloadNow>("DllCanUnloadNow", 61, 0),
    row<Mgr, avifil32_DllGetClassObject>("DllGetClassObject", 62, 12),
    // kRefused, in its order
    row<Mgr, avifil32_refused<0>>("AVIBuildFilter", 1, 12),
    row<Mgr, avifil32_refused<1>>("AVIBuildFilterA", 2, 12),
    row<Mgr, avifil32_refused<2>>("AVIBuildFilterW", 3, 12),
    row<Mgr, avifil32_refused<3>>("AVIClearClipboard", 4, 0),
    row<Mgr, avifil32_refused<4>>("AVIGetFromClipboard", 22, 4),
    row<Mgr, avifil32_refused<5>>("AVIMakeStreamFromClipboard", 25, 12),
    row<Mgr, avifil32_refused<6>>("AVIPutFileOnClipboard", 26, 4),
    row<Mgr, avifil32_refused<7>>("AVIMakeCompressedStream", 23, 16),
    row<Mgr, avifil32_refused<8>>("AVIMakeFileFromStreams", 24, 12),
    row<Mgr, avifil32_refused<9>>("AVISave", 27, 0),
    row<Mgr, avifil32_refused<10>>("AVISaveA", 28, 0),
    row<Mgr, avifil32_refused<11>>("AVISaveW", 34, 0),
    row<Mgr, avifil32_refused<12>>("AVISaveV", 31, 24),
    row<Mgr, avifil32_refused<13>>("AVISaveVA", 32, 24),
    row<Mgr, avifil32_refused<14>>("AVISaveVW", 33, 24),
    row<Mgr, avifil32_refused<15>>("AVISaveOptions", 29, 20),
    row<Mgr, avifil32_refused<16>>("AVISaveOptionsFree", 30, 8),
    row<Mgr, avifil32_refused<17>>("CreateEditableStream", 60, 8),
    row<Mgr, avifil32_refused<18>>("EditStreamClone", 63, 8),
    row<Mgr, avifil32_refused<19>>("EditStreamCopy", 64, 16),
    row<Mgr, avifil32_refused<20>>("EditStreamCut", 65, 16),
    row<Mgr, avifil32_refused<21>>("EditStreamPaste", 66, 24),
    row<Mgr, avifil32_refused<22>>("EditStreamSetInfo", 67, 12),
    row<Mgr, avifil32_refused<23>>("EditStreamSetInfoA", 68, 12),
    row<Mgr, avifil32_refused<24>>("EditStreamSetInfoW", 69, 12),
    row<Mgr, avifil32_refused<25>>("EditStreamSetName", 70, 8),
    row<Mgr, avifil32_refused<26>>("EditStreamSetNameA", 71, 8),
    row<Mgr, avifil32_refused<27>>("EditStreamSetNameW", 72, 8),
    // ---- COM method thunks (internal: reached only through vtables) ------
    internal_row<Mgr, avifil32_AVI_QueryInterface>("Vitreo_AVI_QueryInterface", 0, 12),
    internal_row<Mgr, avifil32_AVI_AddRef>("Vitreo_AVI_AddRef", 0, 4),
    internal_row<Mgr, avifil32_AVI_Release>("Vitreo_AVI_Release", 0, 4),
    // IAVIFile
    internal_row<Mgr, avifil32_IAVIFile_Info>("Vitreo_IAVIFile_Info", 0, 12),
    internal_row<Mgr, avifil32_IAVIFile_GetStream>("Vitreo_IAVIFile_GetStream", 0, 16),
    internal_row<Mgr, avifil32_IAVIFile_CreateStream>("Vitreo_IAVIFile_CreateStream", 0, 12),
    internal_row<Mgr, avifil32_IAVIFile_WriteData>("Vitreo_IAVIFile_WriteData", 0, 16),
    internal_row<Mgr, avifil32_IAVIFile_ReadData>("Vitreo_IAVIFile_ReadData", 0, 16),
    internal_row<Mgr, avifil32_IAVIFile_EndRecord>("Vitreo_IAVIFile_EndRecord", 0, 4),
    internal_row<Mgr, avifil32_IAVIFile_DeleteStream>("Vitreo_IAVIFile_DeleteStream", 0, 12),
    // IPersistFile (+ IAVIPersistFile::Reserved1)
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistGetClassID>>(
        "Vitreo_IPersistFile_GetClassID", 0, 8),
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistIsDirty>>(
        "Vitreo_IPersistFile_IsDirty", 0, 4),
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistLoad>>(
        "Vitreo_IPersistFile_Load", 0, 12),
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistSave>>(
        "Vitreo_IPersistFile_Save", 0, 12),
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistSaveCompleted>>(
        "Vitreo_IPersistFile_SaveCompleted", 0, 8),
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistGetCurFile>>(
        "Vitreo_IPersistFile_GetCurFile", 0, 8),
    internal_row<Mgr, avifil32_IPersistFile_method<Mgr::kPersistReserved1>>(
        "Vitreo_IPersistFile_Reserved1", 0, 4),
    // IAVIStream
    internal_row<Mgr, avifil32_IAVIStream_Create>("Vitreo_IAVIStream_Create", 0, 12),
    internal_row<Mgr, avifil32_IAVIStream_Info>("Vitreo_IAVIStream_Info", 0, 12),
    internal_row<Mgr, avifil32_IAVIStream_FindSample>("Vitreo_IAVIStream_FindSample", 0, 12),
    internal_row<Mgr, avifil32_IAVIStream_ReadFormat>("Vitreo_IAVIStream_ReadFormat", 0, 16),
    internal_row<Mgr, avifil32_IAVIStream_Read>("Vitreo_IAVIStream_Read", 0, 28),
    internal_row<Mgr, avifil32_IAVIStream_ReadData>("Vitreo_IAVIStream_ReadData", 0, 16),
    internal_row<Mgr, avifil32_IAVIStream_write_method<Mgr::kStreamSetFormat>>(
        "Vitreo_IAVIStream_SetFormat", 0, 16),
    internal_row<Mgr, avifil32_IAVIStream_write_method<Mgr::kStreamWrite>>(
        "Vitreo_IAVIStream_Write", 0, 32),
    internal_row<Mgr, avifil32_IAVIStream_write_method<Mgr::kStreamDelete>>(
        "Vitreo_IAVIStream_Delete", 0, 12),
    internal_row<Mgr, avifil32_IAVIStream_write_method<Mgr::kStreamWriteData>>(
        "Vitreo_IAVIStream_WriteData", 0, 16),
    internal_row<Mgr, avifil32_IAVIStream_write_method<Mgr::kStreamSetInfo>>(
        "Vitreo_IAVIStream_SetInfo", 0, 12),
    // IAVIStreaming
    internal_row<Mgr, avifil32_return_ok>("Vitreo_IAVIStreaming_Begin", 0, 16),
    internal_row<Mgr, avifil32_return_ok>("Vitreo_IAVIStreaming_End", 0, 4),
    // IGetFrame
    internal_row<Mgr, avifil32_IGetFrame_GetFrame>("Vitreo_IGetFrame_GetFrame", 0, 8),
    internal_row<Mgr, avifil32_return_ok>("Vitreo_IGetFrame_Begin", 0, 16),
    internal_row<Mgr, avifil32_return_ok>("Vitreo_IGetFrame_End", 0, 4),
    internal_row<Mgr, avifil32_IGetFrame_SetFormat>("Vitreo_IGetFrame_SetFormat", 0, 28),
};

/// Every public row carries kExports' ordinal and stdcall bytes (0 and 0 for
/// a name kExports lacks), and every refused row's name is kRefused's.
consteval bool rows_match_specs() {
    for (const auto& r : kAvifil32Exports) {
        if (r.internal) continue;
        const ExportSpec* spec = spec_of(r.name);
        if ((spec ? spec->ordinal : u16{0}) != r.ordinal) return false;
        if ((spec ? spec->stdcall_bytes : u16{0}) != r.stdcall_bytes) return false;
    }
    constexpr usize kFirstRefused = 44;
    for (usize i = 0; i < std::size(kRefused); ++i) {
        if (kAvifil32Exports[kFirstRefused + i].name != std::string_view(kRefused[i].name)) {
            return false;
        }
    }
    return true;
}
static_assert(rows_match_specs(), "avifil32 rows disagree with kExports or kRefused");

} // namespace

DllExports create_avifil32_thunks(Avifil32Manager& mgr) {
    DllExports exports;
    append_rows(exports, kAvifil32Exports, mgr);
    return exports;
}

} // namespace vitreo::winapi::avifil32
