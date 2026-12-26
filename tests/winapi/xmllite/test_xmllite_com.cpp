// SPDX-License-Identifier: LGPL-2.1-only
// XmlLite.dll's guest-facing objects, both bitnesses: export table (the real
// DLL's names and ordinals, the SDK x86 import library's stdcall sizes),
// creation and QueryInterface rules and stream use as recorded on Windows 11
// (tests/oracle_data/xmllite_probe{32,64}.expected, API / WAPI lines), and a
// read and a write through guest streams. Guest COM methods are host stand-ins
// reached through the injected guest-call hook.

#include "winapi/system/xmllite/xmllite.hpp"
#include "winapi/system/xmllite/xmllite_constants.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::xmllite;

constexpr GuestAddr kThunkBase = 0x70000000;
constexpr GuestAddr kData = 0x00100000;
constexpr u64 kDataSize = 0x00100000;
constexpr GuestAddr kStack = 0x00300000;
constexpr GuestAddr kFakeFns = 0x60000000;

class XmlLiteCom : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        x64 = GetParam();
        ASSERT_TRUE(memory.map_region(kData, kDataSize, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        if (x64) cpu.init_long_mode();
        else cpu.init_protected_mode();
        marshaler.attach_cpu(cpu);
        next = kData + 0x1000;
        set_xmllite_runtime(XmlLiteRuntime{
            [this](GuestAddr fn, const u64* args, usize n, bool is64) -> u64 {
                EXPECT_EQ(is64, x64);
                auto it = fake.find(fn);
                if (it == fake.end()) {
                    ADD_FAILURE() << "unexpected guest call " << std::hex << fn;
                    return 0x80004005;
                }
                return it->second(std::vector<u64>(args, args + n));
            },
            [this](u64 size) -> GuestAddr {
                const GuestAddr p = next;
                next += (size + 15) & ~u64{15};
                return p;
            },
            [](GuestAddr) {}});
        ASSERT_TRUE(registry.register_dll("xmllite.dll", create_xmllite_thunks(registry)).is_ok());
    }

    u32 ptr() const { return x64 ? 8u : 4u; }
    u64 rd(GuestAddr a) { return x64 ? memory.read_u64(a).value() : memory.read_u32(a).value(); }
    void wr(GuestAddr a, u64 v) {
        if (x64) (void)memory.write_u64(a, v);
        else (void)memory.write_u32(a, static_cast<u32>(v));
    }
    GuestAddr alloc(u64 n) {
        const GuestAddr p = next;
        next += (n + 15) & ~u64{15};
        return p;
    }
    GuestAddr guid(const Guid& g) {
        const GuestAddr p = alloc(16);
        const auto b = guid_to_le_bytes(g);
        (void)memory.write_bytes(p, b.data(), b.size());
        return p;
    }
    GuestAddr wstr(std::u16string_view s) {
        const GuestAddr p = alloc((s.size() + 1) * 2);
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(p + 2 * i, s[i]);
        (void)memory.write_u16(p + 2 * s.size(), 0);
        return p;
    }
    std::u16string read_wstr(GuestAddr p) {
        std::u16string s;
        for (;; p += 2) {
            const u16 c = memory.read_u16(p).value();
            if (!c) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }

    /// Call a handler with the guest ABI of the bitness under test.
    u64 invoke(const std::function<void(Marshaler&)>& h, std::initializer_list<u64> args) {
        cpu.gpr.rsp = kStack + 0x8000;
        const std::vector<u64> a(args);
        if (x64) {
            u64* regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            for (usize i = 0; i < a.size(); ++i) {
                if (i < 4) *regs[i] = a[i];
                (void)memory.write_u64(cpu.gpr.rsp + 8 + 8 * i, a[i]);
            }
        } else {
            for (usize i = 0; i < a.size(); ++i)
                (void)memory.write_u32(cpu.gpr.rsp + 4 + 4 * i, static_cast<u32>(a[i]));
        }
        h(marshaler);
        return x64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }

    u64 export_call(const char* name, std::initializer_list<u64> args) {
        const auto addr = registry.get_thunk_address("xmllite.dll", name);
        EXPECT_TRUE(addr.is_ok()) << name;
        const auto h = registry.resolve_handler(addr.value());
        return invoke(*h.value(), args);
    }

    /// Call vtable slot @p slot of the object at @p obj.
    u64 method(GuestAddr obj, u32 slot, std::vector<u64> args) {
        const GuestAddr vt = static_cast<GuestAddr>(rd(obj));
        const GuestAddr fn = static_cast<GuestAddr>(rd(vt + slot * ptr()));
        const auto h = registry.resolve_handler(fn);
        EXPECT_TRUE(h.is_ok());
        args.insert(args.begin(), obj);
        cpu.gpr.rsp = kStack + 0x8000;
        if (x64) {
            u64* regs[] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
            for (usize i = 0; i < args.size(); ++i) {
                if (i < 4) *regs[i] = args[i];
                (void)memory.write_u64(cpu.gpr.rsp + 8 + 8 * i, args[i]);
            }
        } else {
            for (usize i = 0; i < args.size(); ++i)
                (void)memory.write_u32(cpu.gpr.rsp + 4 + 4 * i, static_cast<u32>(args[i]));
        }
        (*h.value())(marshaler);
        return x64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
    }

    /// A guest IStream stand-in (14 slots) over @p data; logs QueryInterface
    /// IIDs and collects writes.
    struct FakeStream {
        GuestAddr obj{0};
        std::string data;
        usize pos{0};
        std::string written;
        std::vector<Guid> qis;
        int refs{1};
    };
    GuestAddr make_stream(FakeStream& s) {
        const GuestAddr vt = alloc(14 * ptr());
        s.obj = alloc(16);
        wr(s.obj, vt);
        for (u32 i = 0; i < 14; ++i) {
            const GuestAddr fn = kFakeFns + 0x100 * fake_objects + 0x10 * i;
            wr(vt + i * ptr(), fn);
            FakeStream* sp = &s;
            fake[fn] = [this, sp, i](const std::vector<u64>& a) -> u64 {
                switch (i) {
                    case 0: {
                        std::array<u8, 16> b{};
                        (void)memory.read_bytes(static_cast<GuestAddr>(a[1]), b.data(), 16);
                        const Guid g = guid_from_le_bytes(b);
                        sp->qis.push_back(g);
                        if (g == kIID_IUnknown || g == kIID_IStream || g == kIID_ISequentialStream) {
                            wr(static_cast<GuestAddr>(a[2]), sp->obj);
                            ++sp->refs;
                            return 0;
                        }
                        wr(static_cast<GuestAddr>(a[2]), 0);
                        return 0x80004002;
                    }
                    case 1: return static_cast<u64>(++sp->refs);
                    case 2: return static_cast<u64>(--sp->refs);
                    case 3: {  // Read
                        const usize n = std::min<usize>(a[2], sp->data.size() - sp->pos);
                        (void)memory.write_bytes(static_cast<GuestAddr>(a[1]),
                                                 reinterpret_cast<const u8*>(sp->data.data()) + sp->pos, n);
                        sp->pos += n;
                        if (a[3]) (void)memory.write_u32(static_cast<GuestAddr>(a[3]), static_cast<u32>(n));
                        return n < a[2] ? 1 : 0;
                    }
                    case 4: {  // Write
                        std::string chunk(a[2], '\0');
                        (void)memory.read_bytes(static_cast<GuestAddr>(a[1]), reinterpret_cast<u8*>(chunk.data()), a[2]);
                        sp->written += chunk;
                        if (a[3]) (void)memory.write_u32(static_cast<GuestAddr>(a[3]), static_cast<u32>(a[2]));
                        return 0;
                    }
                    default: return 0x80004001;
                }
            };
        }
        ++fake_objects;
        return s.obj;
    }

    bool x64{true};
    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    ThunkRegistry registry{kThunkBase};
    GuestAddr next{0};
    std::map<GuestAddr, std::function<u64(const std::vector<u64>&)>> fake;
    u32 fake_objects{0};
};

// IXmlReader slots (xmllite_sdk.inc): 3 SetInput, 6 Read, 14 GetLocalName,
// 16 GetValue; IXmlWriter: 3 SetOutput, 27 WriteStartElement, 28 WriteString,
// 15 WriteEndElement, 31 Flush.
TEST_P(XmlLiteCom, ExportTableIsTheRealDllsAndTheSdkLibs) {
    const DllExports e = create_xmllite_thunks(registry);
    struct Row {
        const char* name;
        u16 ordinal;
        u16 bytes;
    };
    const Row want[] = {{"CreateXmlReader", 1, 12},
                        {"CreateXmlReaderInputWithEncodingCodePage", 2, 24},
                        {"CreateXmlReaderInputWithEncodingName", 3, 24},
                        {"CreateXmlWriter", 4, 12},
                        {"CreateXmlWriterOutputWithEncodingCodePage", 5, 16},
                        {"CreateXmlWriterOutputWithEncodingName", 6, 16}};
    usize public_count = 0;
    for (const auto& entry : e.entries) {
        if (entry.internal) continue;
        ++public_count;
        bool found = false;
        for (const Row& r : want) {
            if (entry.name != r.name) continue;
            found = true;
            EXPECT_EQ(entry.ordinal, r.ordinal) << r.name;
            EXPECT_EQ(entry.stdcall_bytes, r.bytes) << r.name;
        }
        EXPECT_TRUE(found) << entry.name;
    }
    EXPECT_EQ(public_count, 6u);
    EXPECT_EQ(std::size(kIXmlReaderMethods), 3u + 23u);
    EXPECT_EQ(std::size(kIXmlWriterMethods), 3u + 29u);
    EXPECT_EQ(std::size(kIXmlWriterLiteMethods), 3u + 28u);
    // Slot thunks are not reachable through GetProcAddress.
    EXPECT_TRUE(registry.get_thunk_address("xmllite.dll", "XmlLite_Reader_Read").is_err());
}

TEST_P(XmlLiteCom, CreationAndQueryInterfaceFollowTheRecording) {
    const GuestAddr ppv = alloc(8);
    // "API create null ppv=80070057"
    EXPECT_EQ(export_call("CreateXmlReader", {guid(kIID_IXmlReader), 0, 0}), E_INVALIDARG);
    // "API create writer-iid=80004002 out=NULL".
    wr(ppv, 1);
    EXPECT_EQ(export_call("CreateXmlReader", {guid(kIID_IXmlWriter), ppv, 0}), E_NOINTERFACE);
    EXPECT_EQ(rd(ppv), 0u);
    EXPECT_EQ(export_call("CreateXmlReader", {guid(kIID_IXmlReader), ppv, 0}), S_OK);
    const GuestAddr reader = static_cast<GuestAddr>(rd(ppv));
    ASSERT_NE(reader, 0u);
    // "API qi resolver=80004002 out=NULL", "API qi null=80070057".
    const GuestAddr out = alloc(8);
    wr(out, 1);
    EXPECT_EQ(method(reader, 0, {guid(kIID_IXmlResolver), out}), E_NOINTERFACE);
    EXPECT_EQ(rd(out), 0u);
    EXPECT_EQ(method(reader, 0, {guid(kIID_IUnknown), 0}), E_INVALIDARG);
    EXPECT_EQ(method(reader, 0, {guid(kIID_IUnknown), out}), S_OK);
    EXPECT_EQ(rd(out), reader);
    EXPECT_EQ(method(reader, 2, {}), 1u);  // Release
    // GetProperty defaults: ReadState Closed, MaxElementDepth 256.
    EXPECT_EQ(method(reader, 4, {XmlReaderProperty_ReadState, out}), S_OK);
    EXPECT_EQ(rd(out), XmlReadState_Closed);
    EXPECT_EQ(method(reader, 4, {XmlReaderProperty_MaxElementDepth, out}), S_OK);
    EXPECT_EQ(rd(out), 256u);
    EXPECT_EQ(method(reader, 4, {8, out}), E_NOTIMPL);
    EXPECT_EQ(method(reader, 0 + 4, {1, 0}), E_INVALIDARG);
    EXPECT_EQ(method(reader, 2, {}), 0u);

    // CreateXmlWriter: IXmlWriterLite is its own object ("WAPI create lite",
    // "WAPI qi lite=80004002").
    EXPECT_EQ(export_call("CreateXmlWriter", {guid(kIID_IXmlWriterLite), ppv, 0}), S_OK);
    const GuestAddr lite = static_cast<GuestAddr>(rd(ppv));
    EXPECT_EQ(method(lite, 0, {guid(kIID_IXmlWriter), out}), E_NOINTERFACE);
    EXPECT_EQ(method(lite, 2, {}), 0u);
    EXPECT_EQ(export_call("CreateXmlWriter", {guid(kIID_IXmlWriter), ppv, 0}), S_OK);
    const GuestAddr writer = static_cast<GuestAddr>(rd(ppv));
    EXPECT_EQ(method(writer, 0, {guid(kIID_IXmlWriterLite), out}), E_NOINTERFACE);
    EXPECT_EQ(method(writer, 4, {XmlWriterProperty_ByteOrderMark, out}), S_OK);
    EXPECT_EQ(rd(out), 1u);
    EXPECT_EQ(method(writer, 2, {}), 0u);

    // Input / output constructors: NULL stream or out pointer fails.
    FakeStream s;
    make_stream(s);
    EXPECT_EQ(export_call("CreateXmlReaderInputWithEncodingCodePage", {s.obj, 0, 1252, 0, 0, 0}), E_INVALIDARG);
    wr(out, 1);
    EXPECT_EQ(export_call("CreateXmlReaderInputWithEncodingCodePage", {0, 0, 1252, 0, 0, out}), E_INVALIDARG);
    EXPECT_EQ(rd(out), 1u);
    EXPECT_EQ(export_call("CreateXmlReaderInputWithEncodingCodePage", {s.obj, 0, 12345, 0, 0, out}), S_OK);
    const GuestAddr input = static_cast<GuestAddr>(rd(out));
    EXPECT_EQ(s.refs, 2);  // "API input refs-stream=2"
    EXPECT_EQ(method(input, 0, {guid(kIID_IStream), out}), E_NOINTERFACE);
    EXPECT_EQ(method(input, 2, {}), 0u);
    EXPECT_EQ(s.refs, 1);
    EXPECT_EQ(export_call("CreateXmlWriterOutputWithEncodingName", {0, 0, 0, out}), E_INVALIDARG);
}

TEST_P(XmlLiteCom, ReadsThroughTheGuestStream) {
    FakeStream s;
    s.data = "<a b='1'>t&amp;</a>";
    make_stream(s);
    const GuestAddr ppv = alloc(8);
    ASSERT_EQ(export_call("CreateXmlReader", {guid(kIID_IXmlReader), ppv, 0}), S_OK);
    const GuestAddr r = static_cast<GuestAddr>(rd(ppv));
    EXPECT_EQ(method(r, 3, {s.obj}), S_OK);
    // "setinput-log": the private input IID, then IStream.
    ASSERT_GE(s.qis.size(), 2u);
    EXPECT_EQ(s.qis[0], kIID_XmlReaderInputPrivate);
    EXPECT_EQ(s.qis[1], kIID_IStream);
    const GuestAddr type = alloc(8), str = alloc(8), len = alloc(8);
    EXPECT_EQ(method(r, 6, {type}), S_OK);
    EXPECT_EQ(memory.read_u32(type).value(), XmlNodeType_Element);
    EXPECT_EQ(method(r, 14, {str, len}), S_OK);
    EXPECT_EQ(read_wstr(static_cast<GuestAddr>(rd(str))), u"a");
    EXPECT_EQ(memory.read_u32(len).value(), 1u);
    const GuestAddr name_ptr = static_cast<GuestAddr>(rd(str));
    EXPECT_EQ(method(r, 8, {}), S_OK);  // MoveToFirstAttribute
    EXPECT_EQ(method(r, 16, {str, len}), S_OK);
    EXPECT_EQ(read_wstr(static_cast<GuestAddr>(rd(str))), u"1");
    // The element's name stays valid until the next Read.
    EXPECT_EQ(read_wstr(name_ptr), u"a");
    EXPECT_EQ(method(r, 6, {type}), S_OK);
    EXPECT_EQ(memory.read_u32(type).value(), XmlNodeType_Text);
    EXPECT_EQ(method(r, 16, {str, 0}), S_OK);
    EXPECT_EQ(read_wstr(static_cast<GuestAddr>(rd(str))), u"t&");
    EXPECT_EQ(method(r, 6, {type}), S_OK);
    EXPECT_EQ(memory.read_u32(type).value(), XmlNodeType_EndElement);
    EXPECT_EQ(method(r, 6, {type}), S_FALSE);
    EXPECT_EQ(method(r, 25, {}), 1u);  // IsEOF
    // ReadValueChunk with a NULL count pointer (chunk-null-read).
    EXPECT_EQ(method(r, 17, {str, 4, 0}), E_INVALIDARG);
    EXPECT_EQ(s.refs, 2);
    EXPECT_EQ(method(r, 2, {}), 0u);
    EXPECT_EQ(s.refs, 1);
}

TEST_P(XmlLiteCom, WritesThroughTheGuestStreamOnFlush) {
    FakeStream s;
    make_stream(s);
    const GuestAddr ppv = alloc(8);
    ASSERT_EQ(export_call("CreateXmlWriter", {guid(kIID_IXmlWriter), ppv, 0}), S_OK);
    const GuestAddr w = static_cast<GuestAddr>(rd(ppv));
    EXPECT_EQ(method(w, 3, {s.obj}), S_OK);
    ASSERT_GE(s.qis.size(), 2u);
    EXPECT_EQ(s.qis[0], kIID_XmlWriterOutputPrivate);
    EXPECT_EQ(s.qis[1], kIID_IStream);
    EXPECT_EQ(method(w, 27, {0, wstr(u"a"), 0}), S_OK);
    EXPECT_EQ(method(w, 28, {wstr(u"t<")}), S_OK);
    EXPECT_EQ(s.written, "");  // buffered until Flush ("granularity")
    EXPECT_EQ(method(w, 15, {}), S_OK);
    EXPECT_EQ(method(w, 31, {}), S_OK);
    EXPECT_EQ(s.written, "<a>t&lt;</a>");
    // WriteChars(NULL, 1) and an E_UNEXPECTED write without output.
    EXPECT_EQ(method(w, 10, {0, 1}), E_INVALIDARG);
    EXPECT_EQ(method(w, 3, {0}), S_OK);
    EXPECT_EQ(method(w, 27, {0, wstr(u"b"), 0}), E_UNEXPECTED);
    EXPECT_EQ(method(w, 2, {}), 0u);
    EXPECT_EQ(s.refs, 1);
}

INSTANTIATE_TEST_SUITE_P(Bitness, XmlLiteCom, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace
