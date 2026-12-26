// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_ole_helper_objects.cpp
/// @brief CreateBindCtx, CreateDataAdviseHolder, CreateOleAdviseHolder,
///        CreateErrorInfo / SetErrorInfo / GetErrorInfo (shared with
///        oleaut32), OleRegGetUserType, OleRegEnumVerbs and oleaut32's
///        DispGetIDsOfNames, driven through their exported thunks on both
///        bitnesses. Expected values: Microsoft Learn and
///        tests/oracle_data/ole_helpers_probe{32,64}.expected (the line each
///        check comes from is quoted).

#include "com_test_common.hpp"

#include <winapi/com/oleaut32/oleaut32.hpp>

#include <map>
#include <string>
#include <vector>

namespace {

constexpr GuestAddr kData = 0x00100000;
constexpr GuestAddr kStack = 0x00200000;
constexpr u32 kSOk = 0, kSFalse = 1;
constexpr u32 kENotImpl = 0x80004001u, kENoInterface = 0x80004002u, kEFail = 0x80004005u,
              kEInvalidArg = 0x80070057u;

const Guid kIidUnknown{0x00000000u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidBindCtx{0x0000000Eu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidStream{0x0000000Cu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kIidErrorInfo{0x1CF2B120u, 0x547D, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};
const Guid kIidCreateErrorInfo{0x22F03340u, 0x547D, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};
const Guid kIidSupportErrorInfo{0xDF0B3D60u, 0x548F, 0x101B, {0x8E, 0x65, 0x08, 0x00, 0x2B, 0x2B, 0xD1, 0x19}};

class OleHelperTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        ASSERT_TRUE(memory_.map_region(kData, 0x40000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(kStack, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory_.map_region(ComCoreManager::COM_SCRATCH_BASE, ComCoreManager::COM_SCRATCH_SIZE,
                                       MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(registry_.register_dll("ole32.dll", create_com_core_thunks(mgr_)).is_ok());
        ASSERT_TRUE(registry_.register_dll("probe.dll", probe_exports()).is_ok());
        mgr_.set_thunk_registry(&registry_);
        mgr_.set_registry(&reg_);
        mgr_.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) {
            return invoke(fn, args, n);
        });
        for (const char* name : {"Sink_QueryInterface", "Sink_AddRef", "Sink_Release",
                                 "Sink_OnDataChange", "Sink_OnViewChange", "Sink_OnRename",
                                 "Sink_OnSave", "Sink_OnClose"}) {
            sink_vtbl_.push_back(registry_.get_thunk_address("probe.dll", name).value());
        }
        for (const char* name : {"Data_QueryInterface", "Sink_AddRef", "Sink_Release", "Data_GetData"}) {
            data_vtbl_.push_back(registry_.get_thunk_address("probe.dll", name).value());
        }
        (void)mgr_.co_initialize();
    }

    bool x64() const { return GetParam(); }
    u32 ps() const { return x64() ? 8u : 4u; }

    // --- A nested guest call: the handler behind a thunk address runs on its
    // own CPU state with the arguments laid out per ABI.
    u64 invoke(GuestAddr fn, const u64* args, usize n) {
        auto handler = registry_.resolve_handler(fn);
        if (handler.is_err()) {
            ADD_FAILURE() << "guest call to an unknown address 0x" << std::hex << fn;
            return 0;
        }
        cpu::CpuState c;
        if (x64()) c.init_long_mode(); else c.init_protected_mode();
        const GuestAddr sp = kStack + 0xF000 - depth_ * 0x400;
        ++depth_;
        c.set_sp(sp);
        if (!x64()) {
            (void)memory_.write_u32(sp, 0xDEADBEEF);
            for (usize i = 0; i < n; ++i) (void)memory_.write_u32(sp + 4 + 4 * i, static_cast<u32>(args[i]));
        } else {
            u64* regs[4] = {&c.gpr.rcx, &c.gpr.rdx, &c.gpr.r8, &c.gpr.r9};
            for (usize i = 0; i < n; ++i) {
                if (i < 4) *regs[i] = args[i];
                else (void)memory_.write_u64(sp + 0x28 + 8 * (i - 4), args[i]);
            }
        }
        Marshaler m(memory_);
        m.attach_cpu(c);
        (*handler.value())(m);
        --depth_;
        return x64() ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
    }
    u32 call(const char* dll, const char* name, std::initializer_list<u64> args) {
        std::vector<u64> v(args);
        return static_cast<u32>(invoke(registry_.get_thunk_address(dll, name).value(), v.data(), v.size()));
    }
    u32 ole(const char* name, std::initializer_list<u64> args) { return call("ole32.dll", name, args); }
    u32 method(GuestAddr obj, u32 slot, std::initializer_list<u64> rest) {
        std::vector<u64> v{obj};
        v.insert(v.end(), rest);
        const GuestAddr vtbl = ptr(obj);
        return static_cast<u32>(invoke(ptr(vtbl + slot * ps()), v.data(), v.size()));
    }
    GuestAddr ptr(GuestAddr at) {
        return x64() ? memory_.read_u64(at).value_or(0) : memory_.read_u32(at).value_or(0);
    }
    void set_ptr(GuestAddr at, u64 v) {
        if (x64()) (void)memory_.write_u64(at, v); else (void)memory_.write_u32(at, static_cast<u32>(v));
    }
    GuestAddr guid_at(GuestAddr at, const Guid& g) {
        (void)memory_.write_bytes(at, reinterpret_cast<const Byte*>(&g), sizeof g);
        return at;
    }
    GuestAddr wstr(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i <= s.size(); ++i) (void)memory_.write_u16(at + 2 * i, i < s.size() ? s[i] : 0);
        return at;
    }
    std::u16string read_w(GuestAddr at) {
        std::u16string s;
        for (GuestAddr p = at; p != 0; p += 2) {
            const u16 c = memory_.read_u16(p).value_or(0);
            if (c == 0) break;
            s.push_back(static_cast<char16_t>(c));
        }
        return s;
    }

    // --- Fake guest objects (probe.dll): counted IUnknowns, advise sinks,
    // data objects and a type info, each logging what it is asked.
    GuestAddr new_object(const std::vector<GuestAddr>& vtbl) {
        const GuestAddr obj = next_obj_;
        next_obj_ += 0x200;
        set_ptr(obj, obj + 0x10);
        for (usize i = 0; i < vtbl.size(); ++i) set_ptr(obj + 0x10 + i * ps(), vtbl[i]);
        refs_[obj] = 1;
        return obj;
    }
    GuestAddr new_unknown() { return new_object({sink_vtbl_[0], sink_vtbl_[1], sink_vtbl_[2]}); }
    GuestAddr new_sink(int id) { GuestAddr s = new_object(sink_vtbl_); ids_[s] = id; return s; }
    GuestAddr new_data() { return new_object(data_vtbl_); }

    DllExports probe_exports() {
        DllExports e;
        auto add = [&](const char* name, std::function<u64(Marshaler&)> f) {
            e.entries.push_back({name, 0, [f](Marshaler& m) { m.set_return(f(m)); }, 0});
        };
        add("Sink_QueryInterface", [this](Marshaler& m) -> u64 {
            auto g = m.read_struct<Guid>(m.arg_ptr(1)).value();
            if (g == kIidUnknown) { ++refs_[m.arg_ptr(0)]; (void)m.write_ptr(m.arg_ptr(2), m.arg_ptr(0)); return 0; }
            (void)m.write_ptr(m.arg_ptr(2), 0);
            return kENoInterface;
        });
        add("Sink_AddRef", [this](Marshaler& m) -> u64 { return static_cast<u64>(++refs_[m.arg_ptr(0)]); });
        add("Sink_Release", [this](Marshaler& m) -> u64 { return static_cast<u64>(--refs_[m.arg_ptr(0)]); });
        add("Sink_OnDataChange", [this](Marshaler& m) -> u64 {
            const GuestAddr fmt = m.arg_ptr(1), medium = m.arg_ptr(2);
            log_.push_back("sink" + std::to_string(ids_[m.arg_ptr(0)]) + " OnDataChange cf=" +
                           std::to_string(m.read_u16(fmt).value_or(0xFFFF)) + " medium.tymed=" +
                           std::to_string(m.read_u32(medium).value_or(99)));
            return 0;
        });
        add("Sink_OnViewChange", [this](Marshaler&) -> u64 { log_.push_back("OnViewChange"); return 0; });
        add("Sink_OnRename", [this](Marshaler& m) -> u64 {
            log_.push_back("sink" + std::to_string(ids_[m.arg_ptr(0)]) + " OnRename");
            return 0;
        });
        add("Sink_OnSave", [this](Marshaler& m) -> u64 {
            log_.push_back("sink" + std::to_string(ids_[m.arg_ptr(0)]) + " OnSave");
            return 0;
        });
        add("Sink_OnClose", [this](Marshaler& m) -> u64 {
            log_.push_back("sink" + std::to_string(ids_[m.arg_ptr(0)]) + " OnClose");
            return 0;
        });
        add("Data_QueryInterface", [](Marshaler& m) -> u64 { (void)m.write_ptr(m.arg_ptr(2), 0); return kENoInterface; });
        add("Data_GetData", [this](Marshaler& m) -> u64 {
            log_.push_back("data GetData cf=" + std::to_string(m.read_u16(m.arg_ptr(1)).value_or(0)));
            if (getdata_hr_ != 0) return getdata_hr_;
            (void)m.write_u32(m.arg_ptr(2), 1);  // TYMED_HGLOBAL, handle 0
            return 0;
        });
        add("SysAllocStringLen", [this](Marshaler& m) -> u64 {
            // Stand-in for oleaut32's allocator: a length-prefixed copy.
            const GuestAddr src = m.arg_ptr(0);
            const u32 len = m.arg32(1);
            const GuestAddr at = next_bstr_;
            next_bstr_ += (len + 4) * 2 + 8;
            (void)m.write_u32(at, len * 2);
            for (u32 i = 0; i <= len; ++i) (void)m.write_u16(at + 4 + 2 * i, i < len ? m.read_u16(src + 2 * i).value_or(0) : 0);
            return at + 4;
        });
        add("GetUserDefaultLCID", [](Marshaler&) -> u64 { return 0x409; });
        add("Custom_QueryInterface", [this](Marshaler& m) -> u64 {
            const GuestAddr self = m.arg_ptr(0);
            auto g = m.read_struct<Guid>(m.arg_ptr(1)).value();
            const Guid imarshal{0x00000003u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
            if (g == kIidUnknown) { ++refs_[self]; (void)m.write_ptr(m.arg_ptr(2), self); return 0; }
            if (g == imarshal) { ++refs_[self]; (void)m.write_ptr(m.arg_ptr(2), self + 0x100); return 0; }
            (void)m.write_ptr(m.arg_ptr(2), 0);
            return kENoInterface;
        });
        add("Marshal_AddRef", [this](Marshaler& m) -> u64 { return static_cast<u64>(++refs_[m.arg_ptr(0) - 0x100]); });
        add("Marshal_Release", [this](Marshaler& m) -> u64 { return static_cast<u64>(--refs_[m.arg_ptr(0) - 0x100]); });
        add("Marshal_GetUnmarshalClass", [this](Marshaler& m) -> u64 {
            log_.push_back("GetUnmarshalClass ctx=" + std::to_string(m.arg32(3)));
            const Guid c{0x5A5A5A5Au, 0x1111, 0x2222, {1, 2, 3, 4, 5, 6, 7, 8}};
            (void)m.write_struct<Guid>(m.arg_ptr(6), c);
            return 0;
        });
        add("Marshal_GetMarshalSizeMax", [this](Marshaler& m) -> u64 {
            log_.push_back("GetMarshalSizeMax");
            (void)m.write_u32(m.arg_ptr(6), 100);
            return 0;
        });
        add("Marshal_MarshalInterface", [this](Marshaler& m) -> u64 {
            log_.push_back("MarshalInterface");
            const char data[] = "CUSTOMDATA";
            written_.insert(written_.end(), data, data + 10);
            return 0;
        });
        add("Enum_Next", [this](Marshaler& m) -> u64 {
            if (enum_pos_ >= formats_.size()) { if (m.arg_ptr(3)) (void)m.write_u32(m.arg_ptr(3), 0); return 1; }
            const u32 fsz = x64() ? 32u : 20u;
            std::vector<u8> f(fsz, 0);
            std::memcpy(f.data(), &formats_[enum_pos_++], 2);
            (void)m.memory().write_bytes(m.arg_ptr(2), f.data(), f.size());
            if (m.arg_ptr(3)) (void)m.write_u32(m.arg_ptr(3), 1);
            return 0;
        });
        add("Data_EnumFormatEtc", [this](Marshaler& m) -> u64 {
            log_.push_back("EnumFormatEtc dir=" + std::to_string(m.arg32(1)));
            if (enum_obj_ == 0) { (void)m.write_ptr(m.arg_ptr(2), 0); return kENotImpl; }
            enum_pos_ = 0;
            ++refs_[enum_obj_];
            (void)m.write_ptr(m.arg_ptr(2), enum_obj_);
            return 0;
        });
        add("RegisterClipboardFormatW", [](Marshaler&) -> u64 { return 0xC123; });
        add("Stream_Read", [this](Marshaler& m) -> u64 {
            const u32 want = m.arg32(2);
            const usize n = std::min<usize>(want, stream_.size() - stream_pos_);
            (void)m.memory().write_bytes(m.arg_ptr(1), stream_.data() + stream_pos_, n);
            stream_pos_ += n;
            if (m.arg_ptr(3) != 0) (void)m.write_u32(m.arg_ptr(3), static_cast<u32>(n));
            return n == want ? 0u : 1u;
        });
        add("Stream_Write", [this](Marshaler& m) -> u64 {
            const u32 n = m.arg32(2);
            std::vector<u8> bytes(n);
            (void)m.memory().read_bytes(m.arg_ptr(1), bytes.data(), n);
            written_.insert(written_.end(), bytes.begin(), bytes.end());
            if (m.arg_ptr(3) != 0) (void)m.write_u32(m.arg_ptr(3), n);
            return 0;
        });
        add("TypeInfo_GetIDsOfNames", [this](Marshaler& m) -> u64 {
            seen_names_ = m.arg_ptr(1);
            seen_count_ = m.arg32(2);
            seen_ids_ = m.arg_ptr(3);
            for (u32 i = 0; i < seen_count_; ++i) (void)m.write_u32(seen_ids_ + 4 * i, 100 + i);
            if (seen_count_ > 1) { (void)m.write_u32(seen_ids_ + 4, 0xFFFFFFFFu); return 0x80020006u; }
            return 0;
        });
        return e;
    }
    void register_standins() {
        DllExports oa;
        oa.entries.push_back({"SysAllocStringLen", 0, [this](Marshaler& m) {
            u64 a[2] = {m.arg_ptr(0), m.arg32(1)};
            m.set_return(invoke(registry_.get_thunk_address("probe.dll", "SysAllocStringLen").value(), a, 2));
        }, 8});
        ASSERT_TRUE(registry_.register_dll("oleaut32.dll", std::move(oa)).is_ok());
        DllExports u32x;
        u32x.entries.push_back({"RegisterClipboardFormatW", 0, [](Marshaler& m) { m.set_return(0xC123); }, 4});
        ASSERT_TRUE(registry_.register_dll("user32.dll", std::move(u32x)).is_ok());
        DllExports k32;
        k32.entries.push_back({"GetUserDefaultLCID", 0, [](Marshaler& m) { m.set_return(0x409); }, 0});
        ASSERT_TRUE(registry_.register_dll("kernel32.dll", std::move(k32)).is_ok());
    }

    GuestMemory memory_;
    HandleTable handles_;
    VirtualMemoryManager vmm_{memory_};
    HeapManager heap_manager_{vmm_, memory_, handles_};
    ComTaskMemoryManager task_memory_{heap_manager_};
    ComCoreManager mgr_{task_memory_};
    ThunkRegistry registry_{0x70000000};
    capsule::Registry reg_;
    u32 depth_{0};
    GuestAddr next_obj_{kData + 0x20000};
    GuestAddr next_bstr_{kData + 0x30000};
    std::map<GuestAddr, int> refs_;
    std::map<GuestAddr, int> ids_;
    std::vector<std::string> log_;
    std::vector<GuestAddr> sink_vtbl_, data_vtbl_;
    u32 getdata_hr_{0};
    GuestAddr seen_names_{0}, seen_ids_{0};
    u32 seen_count_{0};
    std::vector<u8> stream_, written_;
    usize stream_pos_{0};
    std::vector<u16> formats_;
    usize enum_pos_{0};
    GuestAddr enum_obj_{0};
};

constexpr GuestAddr OUT = kData + 0x100;
constexpr GuestAddr OUT2 = kData + 0x180;
constexpr GuestAddr BUF = kData + 0x400;
constexpr GuestAddr IID = kData + 0x40;
constexpr GuestAddr KEY = kData + 0x800;

TEST_P(OleHelperTest, BindCtxOptionsMatchWindows) {
    register_standins();
    // "createbindctx_reserved1 hr=0x00000000 out_null=0": reserved is ignored.
    ASSERT_EQ(ole("CreateBindCtx", {1, OUT}), kSOk);
    EXPECT_EQ(method(ptr(OUT), 2, {}), 0u);
    ASSERT_EQ(ole("CreateBindCtx", {0, OUT}), kSOk);
    const GuestAddr b = ptr(OUT);
    ASSERT_NE(b, 0u);
    // "qi_ibindctx ... same=1", "qi_istream hr=0x80004002 out_null=1".
    EXPECT_EQ(method(b, 0, {guid_at(IID, kIidBindCtx), OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), b);
    EXPECT_EQ(method(b, 2, {}), 1u);
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(b, 0, {guid_at(IID, kIidStream), OUT2}), kENoInterface);
    EXPECT_EQ(ptr(OUT2), 0u);

    const u32 bo3 = x64() ? 48u : 36u;  // "sizeof ... BIND_OPTS3=48" / "=36"
    // "get_default cb=16 ... bytes=10000000000000000200000000000000cc..."
    std::vector<u8> buf(256, 0xCC);
    auto get = [&](u32 cb) {
        std::fill(buf.begin(), buf.end(), 0xCC);
        std::memcpy(buf.data(), &cb, 4);
        (void)memory_.write_bytes(BUF, buf.data(), buf.size());
        EXPECT_EQ(method(b, 7, {BUF}), kSOk);
        (void)memory_.read_bytes(BUF, buf.data(), buf.size());
    };
    auto u32at = [&](usize at) { u32 v; std::memcpy(&v, buf.data() + at, 4); return v; };
    get(16);
    EXPECT_EQ(u32at(0), 16u);
    EXPECT_EQ(u32at(4), 0u);
    EXPECT_EQ(u32at(8), 2u);   // STGM_READWRITE
    EXPECT_EQ(u32at(12), 0u);
    EXPECT_EQ(buf[16], 0xCC);
    get(0);                    // "get_default cb=0 ... bytes=00000000cccc"
    EXPECT_EQ(u32at(0), 0u);
    EXPECT_EQ(buf[4], 0xCC);
    get(12);                   // "cb=12 ... 0c000000 00000000 02000000 cc"
    EXPECT_EQ(u32at(0), 12u);
    EXPECT_EQ(u32at(8), 2u);
    EXPECT_EQ(buf[12], 0xCC);
    get(200);                  // cbStruct comes back as sizeof(BIND_OPTS3)
    EXPECT_EQ(u32at(0), bo3);
    EXPECT_EQ(u32at(20), 0x15u);   // dwClassContext
    EXPECT_EQ(u32at(24), 0x409u);  // locale
    EXPECT_EQ(buf[bo3], 0xCC);

    // set_bo3 then "get_after_bo3": every field copied.
    std::vector<u8> o3(bo3, 0);
    const u32 fields[] = {bo3, 3, 0x12, 1234, 5, 4, 0x409};
    std::memcpy(o3.data(), fields, sizeof fields);
    const u64 server = 0x1234, hwnd = 0x5678;
    std::memcpy(o3.data() + (x64() ? 32 : 28), &server, ps());
    std::memcpy(o3.data() + (x64() ? 40 : 32), &hwnd, ps());
    (void)memory_.write_bytes(BUF, o3.data(), o3.size());
    EXPECT_EQ(method(b, 6, {BUF}), kSOk);
    get(200);
    EXPECT_EQ(std::vector<u8>(buf.begin(), buf.begin() + bo3), o3);
    // set_bo1 then a BIND_OPTS3-sized get returns 16 bytes, cbStruct 16.
    const u32 o1[] = {16, 1, 2, 7};
    (void)memory_.write_bytes(BUF, reinterpret_cast<const Byte*>(o1), 16);
    EXPECT_EQ(method(b, 6, {BUF}), kSOk);
    get(bo3);
    EXPECT_EQ(u32at(0), 16u);
    EXPECT_EQ(u32at(12), 7u);
    EXPECT_EQ(buf[16], 0xCC);
    // "set cb=0 hr=0x00000000 then get ... 10000000 01..": no change.
    const u32 zero = 0;
    (void)memory_.write_u32(BUF, zero);
    EXPECT_EQ(method(b, 6, {BUF}), kSOk);
    get(bo3);
    EXPECT_EQ(u32at(0), 16u);
    // "set cb=64 hr=0x80070057" on x86; 200 on both.
    (void)memory_.write_u32(BUF, 200);
    EXPECT_EQ(method(b, 6, {BUF}), kEInvalidArg);
    EXPECT_EQ(method(b, 2, {}), 0u);
}

TEST_P(OleHelperTest, BindCtxObjectTablesMatchWindows) {
    register_standins();
    ASSERT_EQ(ole("CreateBindCtx", {0, OUT}), kSOk);
    const GuestAddr b = ptr(OUT);
    const GuestAddr c = new_unknown(), d = new_unknown(), e = new_unknown();
    // "register_bound ... c.refs=2", "register_bound_again ... c.refs=3".
    EXPECT_EQ(method(b, 3, {c}), kSOk);
    EXPECT_EQ(method(b, 3, {c}), kSOk);
    EXPECT_EQ(refs_[c], 3);
    EXPECT_EQ(method(b, 3, {0}), kSOk);              // "register_bound_null hr=0x00000000"
    EXPECT_EQ(method(b, 4, {c}), kSOk);              // "revoke_bound ... c.refs=2"
    EXPECT_EQ(refs_[c], 2);
    EXPECT_EQ(method(b, 4, {d}), 0x800401E9u);       // MK_E_NOTBOUND
    EXPECT_EQ(method(b, 4, {0}), kEInvalidArg);      // "revoke_bound_null hr=0x80070057"
    EXPECT_EQ(method(b, 3, {d}), kSOk);
    EXPECT_EQ(method(b, 5, {}), kSOk);               // "release_bound ... c.refs=1 d.refs=1"
    EXPECT_EQ(refs_[c], 1);
    EXPECT_EQ(refs_[d], 1);
    EXPECT_EQ(method(b, 4, {c}), 0x800401E9u);       // "revoke_after_release"

    EXPECT_EQ(method(b, 9, {wstr(KEY, u"Key"), c}), kSOk);   // "register_param ... c.refs=2"
    EXPECT_EQ(refs_[c], 2);
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(b, 10, {wstr(KEY, u"Key"), OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), c);
    EXPECT_EQ(refs_[c], 3);
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(b, 10, {wstr(KEY, u"key"), OUT2}), kEFail);   // case-sensitive
    EXPECT_EQ(ptr(OUT2), 0u);
    EXPECT_EQ(method(b, 9, {wstr(KEY, u"Key"), d}), kSOk);   // replace: c.refs back to 2
    EXPECT_EQ(refs_[c], 2);
    EXPECT_EQ(refs_[d], 2);
    EXPECT_EQ(method(b, 9, {wstr(KEY, u"Null"), 0}), kEInvalidArg);
    EXPECT_EQ(method(b, 9, {wstr(KEY, u""), e}), kSOk);      // empty key allowed
    EXPECT_EQ(method(b, 10, {wstr(KEY, u""), OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), e);
    EXPECT_EQ(method(b, 12, {wstr(KEY, u"Key")}), kSOk);     // "revoke_param ... d.refs=1"
    EXPECT_EQ(refs_[d], 1);
    EXPECT_EQ(method(b, 12, {wstr(KEY, u"Key")}), kEFail);   // "revoke_param_again hr=0x80004005"
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(b, 11, {OUT2}), kENotImpl);             // "enum_param hr=0x80004001 out_null=1"
    EXPECT_EQ(ptr(OUT2), 0u);
    // "release_last -> 0 c.refs=1 d.refs=1 e.refs=1": everything released.
    EXPECT_EQ(method(b, 3, {c}), kSOk);
    EXPECT_EQ(method(b, 2, {}), 0u);
    // Everything the context held is released; c and e keep the extra
    // reference each GetObjectParam above handed out.
    EXPECT_EQ(refs_[c], 2);
    EXPECT_EQ(refs_[e], 2);
}

TEST_P(OleHelperTest, ErrorObjectAndThreadSlotMatchWindows) {
    register_standins();
    ASSERT_EQ(ole("CreateErrorInfo", {OUT}), kSOk);
    const GuestAddr cei = ptr(OUT);
    // "qi_ierrorinfo hr=0x00000000 distinct=1", "qi_iunknown ... is_cei=1".
    ASSERT_EQ(method(cei, 0, {guid_at(IID, kIidErrorInfo), OUT2}), kSOk);
    const GuestAddr ei = ptr(OUT2);
    EXPECT_NE(ei, cei);
    EXPECT_EQ(method(ei, 0, {guid_at(IID, kIidUnknown), OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), cei);
    EXPECT_EQ(method(cei, 2, {}), 2u);
    EXPECT_EQ(method(ei, 0, {guid_at(IID, kIidCreateErrorInfo), OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), cei);
    EXPECT_EQ(method(cei, 2, {}), 2u);
    EXPECT_EQ(method(cei, 0, {guid_at(IID, kIidSupportErrorInfo), OUT2}), kENoInterface);
    // "fresh getsource hr=0x00000000 bstr=NULL", "fresh gethelpcontext ... ctx=0".
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(ei, 4, {OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), 0u);
    (void)memory_.write_u32(OUT2, 0xDEAD);
    EXPECT_EQ(method(ei, 7, {OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(1), 0u);
    const Guid g{0x11223344u, 0x5566, 0x7788, {1, 2, 3, 4, 5, 6, 7, 8}};
    EXPECT_EQ(method(cei, 3, {guid_at(BUF, g)}), kSOk);
    EXPECT_EQ(method(cei, 4, {wstr(KEY, u"Probe.Source")}), kSOk);
    EXPECT_EQ(method(cei, 5, {wstr(KEY, u"")}), kSOk);
    EXPECT_EQ(method(cei, 7, {42}), kSOk);
    EXPECT_EQ(method(ei, 3, {BUF + 0x40}), kSOk);
    EXPECT_EQ(memory_.read_u32(BUF + 0x40).value_or(0), 0x11223344u);
    EXPECT_EQ(method(ei, 4, {OUT2}), kSOk);   // "set getsource ... "Probe.Source" len=12"
    EXPECT_EQ(read_w(ptr(OUT2)), u"Probe.Source");
    const GuestAddr first = ptr(OUT2);
    EXPECT_EQ(method(ei, 4, {OUT2}), kSOk);
    EXPECT_NE(ptr(OUT2), first);              // "getsource copies distinct=1"
    EXPECT_EQ(method(ei, 5, {OUT2}), kSOk);   // "after empty getdescription ... bstr="" len=0"
    EXPECT_NE(ptr(OUT2), 0u);
    EXPECT_EQ(read_w(ptr(OUT2)), u"");
    EXPECT_EQ(method(ei, 7, {OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 42u);
    EXPECT_EQ(method(cei, 4, {0}), kSOk);     // "setsource_null" -> NULL
    EXPECT_EQ(method(ei, 4, {OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), 0u);

    // ole32 SetErrorInfo -> oleaut32 GetErrorInfo: one per-thread object
    // ("set_ole ... refs_after=3", "get_oa ... same=1", "get_ole_empty hr=0x00000001").
    OleAut32Manager oa;
    oa.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) { return invoke(fn, args, n); });
    EXPECT_EQ(ole("SetErrorInfo", {0, ei}), kSOk);   // the slot's reference: 3
    EXPECT_EQ(method(cei, 1, {}), 4u);
    EXPECT_EQ(method(cei, 2, {}), 3u);
    {
        cpu::CpuState c;
        if (x64()) c.init_long_mode(); else c.init_protected_mode();
        c.set_sp(kStack + 0x100);
        if (x64()) { c.gpr.rcx = 0; c.gpr.rdx = OUT2; }
        else { (void)memory_.write_u32(kStack + 0x104, 0); (void)memory_.write_u32(kStack + 0x108, static_cast<u32>(OUT2)); }
        Marshaler m(memory_);
        m.attach_cpu(c);
        EXPECT_EQ(oa.get_error_info(m), kSOk);
        EXPECT_EQ(ptr(OUT2), ei);
    }
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(ole("GetErrorInfo", {0, OUT2}), kSFalse);
    EXPECT_EQ(ptr(OUT2), 0u);
    // "set_ole_reserved hr=0x80070057", "get_ole_reserved hr=0x80070057 ... out_null=1".
    EXPECT_EQ(ole("SetErrorInfo", {1, ei}), kEInvalidArg);
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(ole("GetErrorInfo", {1, OUT2}), kEInvalidArg);
    EXPECT_EQ(ptr(OUT2), 0u);
    EXPECT_EQ(ole("SetErrorInfo", {0, ei}), kSOk);
    EXPECT_EQ(ole("SetErrorInfo", {0, 0}), kSOk);     // "set_null ... get hr=0x00000001"
    EXPECT_EQ(ole("GetErrorInfo", {0, OUT2}), kSFalse);
    // "release_ei -> 1", "release_cei -> 0" after the GetErrorInfo reference.
    EXPECT_EQ(method(ei, 2, {}), 2u);
    EXPECT_EQ(method(ei, 2, {}), 1u);
    EXPECT_EQ(method(cei, 2, {}), 0u);
}

TEST_P(OleHelperTest, DataAdviseHolderMatchesWindows) {
    ASSERT_EQ(ole("CreateDataAdviseHolder", {OUT}), kSOk);
    const GuestAddr h = ptr(OUT);
    // "enum_empty hr=0x00000000 out_null=0" then "next end hr=0x00000001 fetched=0".
    ASSERT_EQ(method(h, 5, {OUT2}), kSOk);
    const GuestAddr empty = ptr(OUT2);
    ASSERT_NE(empty, 0u);
    (void)memory_.write_u32(OUT2 + 0x40, 0xDEAD);
    EXPECT_EQ(method(empty, 3, {1, BUF, OUT2 + 0x40}), kSFalse);
    EXPECT_EQ(memory_.read_u32(OUT2 + 0x40).value_or(1), 0u);
    EXPECT_EQ(method(empty, 2, {}), 0u);

    const GuestAddr data = new_data();
    const GuestAddr s1 = new_sink(1), s2 = new_sink(2), s3 = new_sink(3), s4 = new_sink(4), s5 = new_sink(5);
    const u32 fsz = x64() ? 32u : 20u;
    auto fmt = [&](u16 cf, u32 tymed) {
        std::vector<u8> f(fsz, 0);
        std::memcpy(f.data(), &cf, 2);
        const u32 aspect = 1;
        const i32 lindex = -1;
        std::memcpy(f.data() + (x64() ? 16 : 8), &aspect, 4);
        std::memcpy(f.data() + (x64() ? 20 : 12), &lindex, 4);
        std::memcpy(f.data() + (x64() ? 24 : 16), &tymed, 4);
        (void)memory_.write_bytes(BUF + 0x200, f.data(), f.size());
        return BUF + 0x200;
    };
    // "advise s1 hr=0x00000000 conn=1 s1.refs=2 data.refs=1 getdata=0".
    EXPECT_EQ(method(h, 3, {data, fmt(1, 1), 0, s1, OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 1u);
    EXPECT_EQ(refs_[s1], 2);
    EXPECT_EQ(refs_[data], 1);
    EXPECT_EQ(method(h, 3, {data, fmt(13, 1), 1 /*NODATA*/, s2, OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 2u);
    log_.clear();
    // PRIMEFIRST: one GetData and one notification right away.
    EXPECT_EQ(method(h, 3, {data, fmt(2, 16), 2 /*PRIMEFIRST*/, s3, OUT2}), kSOk);
    EXPECT_EQ(log_, (std::vector<std::string>{"data GetData cf=2", "sink3 OnDataChange cf=2 medium.tymed=1"}));
    EXPECT_EQ(method(h, 3, {data, fmt(1, 1), 4 /*ONLYONCE*/, s4, OUT2}), kSOk);
    log_.clear();
    // "advise s5 primefirst|nodata|dataonstop": notified without data.
    EXPECT_EQ(method(h, 3, {data, fmt(1, 1), 0x43, s5, OUT2}), kSOk);
    EXPECT_EQ(log_, (std::vector<std::string>{"sink5 OnDataChange cf=1 medium.tymed=0"}));
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 5u);
    // "advise null_sink hr=0x80070057 conn=57005".
    (void)memory_.write_u32(OUT2, 0xDEAD);
    EXPECT_EQ(method(h, 3, {data, fmt(1, 1), 0, 0, OUT2}), kEInvalidArg);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 0xDEADu);
    // "advise null_dataobj ... conn=6": no notification without a data object.
    log_.clear();
    EXPECT_EQ(method(h, 3, {0, fmt(1, 1), 2, s1, OUT2}), kSOk);
    EXPECT_TRUE(log_.empty());
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 6u);
    EXPECT_EQ(method(h, 4, {6}), kSOk);

    // EnumAdvise: STATDATA with PRIMEFIRST stripped ("advf=0x41" for s5).
    ASSERT_EQ(method(h, 5, {OUT2}), kSOk);
    const GuestAddr en = ptr(OUT2);
    const u32 sd = x64() ? 56u : 32u;
    (void)memory_.write_u32(OUT2 + 0x40, 0);
    EXPECT_EQ(method(en, 3, {8, BUF, OUT2 + 0x40}), kSFalse);  // "next8 hr=0x00000001 fetched=5"
    EXPECT_EQ(memory_.read_u32(OUT2 + 0x40).value_or(0), 5u);
    const u32 want_advf[5] = {0, 1, 0, 4, 0x41};
    const u16 want_cf[5] = {1, 13, 2, 1, 1};
    const GuestAddr want_sink[5] = {s1, s2, s3, s4, s5};
    for (u32 i = 0; i < 5; ++i) {
        EXPECT_EQ(memory_.read_u16(BUF + i * sd).value_or(0), want_cf[i]) << i;
        EXPECT_EQ(memory_.read_u32(BUF + i * sd + (x64() ? 32 : 20)).value_or(9), want_advf[i]) << i;
        EXPECT_EQ(ptr(BUF + i * sd + (x64() ? 40 : 24)), want_sink[i]) << i;
        EXPECT_EQ(memory_.read_u32(BUF + i * sd + (x64() ? 48 : 28)).value_or(0), i + 1) << i;
        (void)method(want_sink[i], 2, {});
    }
    EXPECT_EQ(method(en, 5, {}), kSOk);
    EXPECT_EQ(method(en, 4, {2}), kSOk);
    EXPECT_EQ(method(en, 6, {OUT2 + 0x50}), kSOk);   // clone continues at 3
    const GuestAddr cl = ptr(OUT2 + 0x50);
    EXPECT_EQ(method(cl, 3, {1, BUF, 0}), kSOk);
    EXPECT_EQ(memory_.read_u32(BUF + (x64() ? 48 : 28)).value_or(0), 3u);
    (void)method(ptr(BUF + (x64() ? 40 : 24)), 2, {});
    EXPECT_EQ(method(cl, 2, {}), 0u);
    EXPECT_EQ(method(en, 4, {99}), kSFalse);         // "skip99 hr=0x00000001"
    EXPECT_EQ(method(en, 5, {}), kSOk);
    EXPECT_EQ(method(en, 3, {2, BUF, 0}), kEInvalidArg);  // NULL pceltFetched with celt 2
    EXPECT_EQ(method(en, 2, {}), 0u);

    // "send 0": GetData per data sink, NODATA sinks get TYMED_NULL; the
    // ONLYONCE connection goes away ("s4.refs=1").
    log_.clear();
    EXPECT_EQ(method(h, 6, {data, 0, 0}), kSOk);
    EXPECT_EQ(log_, (std::vector<std::string>{
        "data GetData cf=1", "sink1 OnDataChange cf=1 medium.tymed=1",
        "sink2 OnDataChange cf=13 medium.tymed=0",
        "data GetData cf=2", "sink3 OnDataChange cf=2 medium.tymed=1",
        "data GetData cf=1", "sink4 OnDataChange cf=1 medium.tymed=1",
        "sink5 OnDataChange cf=1 medium.tymed=0"}));
    EXPECT_EQ(refs_[s4], 1);
    // "send dataonstop": only the NODATA|DATAONSTOP sink, with data.
    log_.clear();
    EXPECT_EQ(method(h, 6, {data, 0, 0x40}), kSOk);
    EXPECT_EQ(log_, (std::vector<std::string>{"data GetData cf=1", "sink5 OnDataChange cf=1 medium.tymed=1"}));
    // "send getdata_fails": still notified, TYMED_NULL.
    getdata_hr_ = 0x80040064u;
    log_.clear();
    EXPECT_EQ(method(h, 6, {data, 1 /*reserved: not checked*/, 0}), kSOk);
    ASSERT_GE(log_.size(), 2u);
    EXPECT_EQ(log_[1], "sink1 OnDataChange cf=1 medium.tymed=0");
    getdata_hr_ = 0;
    EXPECT_EQ(method(h, 6, {0, 0, 0}), kEInvalidArg);  // "send_null_dataobj hr=0x80070057"
    // Unadvise: "unadvise1_again hr=0x80040004", "unadvise0 hr=0x00000000".
    EXPECT_EQ(method(h, 4, {1}), kSOk);
    EXPECT_EQ(refs_[s1], 1);
    EXPECT_EQ(method(h, 4, {1}), 0x80040004u);
    EXPECT_EQ(method(h, 4, {0}), kSOk);
    EXPECT_EQ(method(h, 4, {999}), 0x80040004u);
    EXPECT_EQ(method(h, 3, {data, fmt(1, 1), 0, s1, OUT2}), kSOk);   // "conn=7"
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 7u);
    EXPECT_EQ(method(h, 2, {}), 0u);
    for (GuestAddr s : {s1, s2, s3, s4, s5, data}) EXPECT_EQ(refs_[s], 1) << s;
}

TEST_P(OleHelperTest, OleAdviseHolderMatchesWindows) {
    ASSERT_EQ(ole("CreateOleAdviseHolder", {OUT}), kSOk);
    const GuestAddr h = ptr(OUT);
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(h, 5, {OUT2}), kENotImpl);    // "enum_empty hr=0x80004001 out_null=1"
    EXPECT_EQ(ptr(OUT2), 0u);
    const GuestAddr s1 = new_sink(1), s2 = new_sink(2), mk = new_unknown();
    EXPECT_EQ(method(h, 3, {s1, OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 1u);
    EXPECT_EQ(method(h, 3, {s2, OUT2}), kSOk);
    EXPECT_EQ(method(h, 3, {s1, OUT2}), kSOk);     // "advise s1_again ... conn=3 refs=3"
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 3u);
    EXPECT_EQ(refs_[s1], 3);
    (void)memory_.write_u32(OUT2, 0xDEAD);
    EXPECT_EQ(method(h, 3, {0, OUT2}), kEInvalidArg);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 0xDEADu);
    log_.clear();
    EXPECT_EQ(method(h, 6, {mk}), kSOk);
    EXPECT_EQ(method(h, 7, {}), kSOk);
    EXPECT_EQ(method(h, 8, {}), kSOk);
    EXPECT_EQ(log_, (std::vector<std::string>{"sink1 OnRename", "sink2 OnRename", "sink1 OnRename",
        "sink1 OnSave", "sink2 OnSave", "sink1 OnSave", "sink1 OnClose", "sink2 OnClose", "sink1 OnClose"}));
    EXPECT_EQ(refs_[mk], 1);
    EXPECT_EQ(method(h, 6, {0}), kEInvalidArg);    // "sendonrename_null hr=0x80070057"
    EXPECT_EQ(method(h, 4, {2}), kSOk);            // "unadvise2 ... s2.refs=1"
    EXPECT_EQ(refs_[s2], 1);
    EXPECT_EQ(method(h, 4, {2}), 0x80040004u);
    EXPECT_EQ(method(h, 4, {0}), 0x80040004u);
    EXPECT_EQ(method(h, 4, {999}), 0x80040004u);
    EXPECT_EQ(method(h, 3, {s2, OUT2}), kSOk);     // "advise_after_unadvise ... conn=2"
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 2u);
    EXPECT_EQ(method(h, 2, {}), 0u);
    EXPECT_EQ(refs_[s1], 1);
    EXPECT_EQ(refs_[s2], 1);
}

TEST_P(OleHelperTest, RegistryUserTypeAndVerbsMatchWindows) {
    auto set = [&](const std::wstring& sub, const std::wstring& value) {
        auto k = reg_.open_key(capsule::HKEY_CURRENT_USER, L"Software\\Classes\\CLSID\\" + sub, true);
        ASSERT_TRUE(k.is_ok());
        if (!value.empty() || sub.find(L"empty") != std::wstring::npos)
            ASSERT_TRUE(reg_.set_value(k.value(), L"", capsule::RegValue{capsule::RegType::Sz, value}).is_ok());
        reg_.close_key(k.value());
    };
    const std::wstring c1 = L"{6E3A1F20-7B2C-4D11-9A55-0F1E2D3C4B5A}";
    const std::wstring c2 = L"{6E3A1F21-7B2C-4D11-9A55-0F1E2D3C4B5A}";
    set(c1, L"Probe Full Type");
    set(c1 + L"\\AuxUserType\\2", L"Probe Short");
    set(c2 + L"\\AuxUserType\\3", L"Probe App");
    const Guid g1{0x6E3A1F20u, 0x7B2C, 0x4D11, {0x9A, 0x55, 0x0F, 0x1E, 0x2D, 0x3C, 0x4B, 0x5A}};
    Guid g2 = g1; g2.data1 = 0x6E3A1F21u;
    Guid unreg = g1; unreg.data1 = 0x6E3A1F2Fu;
    const GuestAddr C = guid_at(kData + 0x60, g1);
    const GuestAddr C2 = guid_at(kData + 0x80, g2);
    const GuestAddr U = guid_at(kData + 0xA0, unreg);
    auto user_type = [&](GuestAddr clsid, u32 form, u32 hr, const std::u16string& want) {
        set_ptr(OUT, 0xDEAD);
        EXPECT_EQ(ole("OleRegGetUserType", {clsid, form, OUT}), hr) << form;
        if (hr == kSOk) EXPECT_EQ(read_w(ptr(OUT)), want) << form;
        else EXPECT_EQ(ptr(OUT), 0u) << form;
    };
    // "usertype c1 form=0..4": 2 = AuxUserType\2, everything else (and a
    // missing AuxUserType\3) the full name.
    user_type(C, 0, kSOk, u"Probe Full Type");
    user_type(C, 1, kSOk, u"Probe Full Type");
    user_type(C, 2, kSOk, u"Probe Short");
    user_type(C, 3, kSOk, u"Probe Full Type");
    user_type(C, 4, kSOk, u"Probe Full Type");
    user_type(C2, 1, 0x80040153u, u"");      // REGDB_E_INVALIDVALUE
    user_type(C2, 2, 0x80040153u, u"");
    user_type(C2, 3, kSOk, u"Probe App");
    user_type(U, 1, 0x80040154u, u"");       // REGDB_E_CLASSNOTREG

    // "c1_noverbkey enumverbs hr=0x80040180", "unregistered ... 0x80040154".
    set_ptr(OUT, 0xDEAD);
    EXPECT_EQ(ole("OleRegEnumVerbs", {C, OUT}), 0x80040180u);
    EXPECT_EQ(ptr(OUT), 0u);
    EXPECT_EQ(ole("OleRegEnumVerbs", {U, OUT}), 0x80040154u);
    // "verbset 9" + "verbset 1" + parsing rules of sets 2, 4, 12, 13, 15.
    for (auto [k, v] : std::vector<std::pair<std::wstring, std::wstring>>{
             {L"1", L"One,0,0"}, {L"0", L"&Edit,0,2"}, {L"10", L" Spaced , 1 , 1 "},
             {L"-3", L"Hide,0,1"}, {L"2", L"NoFlags"}, {L"+5", L"Big,4294967295,-2"},
             {L"07", L"MenuOnly,8"}}) {
        set(c1 + L"\\Verb\\" + k, v);
    }
    ASSERT_EQ(ole("OleRegEnumVerbs", {C, OUT}), kSOk);
    const GuestAddr en = ptr(OUT);
    const u32 ov = x64() ? 24u : 16u;
    (void)memory_.write_u32(OUT2, 0);
    EXPECT_EQ(method(en, 3, {16, BUF, OUT2}), kSFalse);
    ASSERT_EQ(memory_.read_u32(OUT2).value_or(0), 7u);
    struct Want { i32 verb; std::u16string name; u32 flags, attribs; };
    const Want want[] = {{-3, u"Hide", 0, 1}, {0, u"&Edit", 0, 2}, {1, u"One", 0, 0},
                         {2, u"NoFlags", 0, 2}, {5, u"Big", 0x7FFFFFFF, 0xFFFFFFFE},
                         {7, u"MenuOnly", 8, 2}, {10, u" Spaced ", 1, 1}};
    for (u32 i = 0; i < 7; ++i) {
        const GuestAddr at = BUF + i * ov;
        EXPECT_EQ(static_cast<i32>(memory_.read_u32(at).value_or(0)), want[i].verb) << i;
        EXPECT_EQ(read_w(ptr(at + (x64() ? 8 : 4))), want[i].name) << i;
        EXPECT_EQ(memory_.read_u32(at + (x64() ? 16 : 8)).value_or(9), want[i].flags) << i;
        EXPECT_EQ(memory_.read_u32(at + (x64() ? 20 : 12)).value_or(9), want[i].attribs) << i;
    }
    EXPECT_EQ(method(en, 5, {}), kSOk);
    EXPECT_EQ(method(en, 3, {2, BUF, 0}), kEInvalidArg);   // "next2_nullfetched hr=0x80070057"
    EXPECT_EQ(method(en, 3, {0, BUF, OUT2}), kSOk);         // "next0 hr=0x00000000 fetched=0"
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(9), 0u);
    EXPECT_EQ(method(en, 4, {99}), kSFalse);
    EXPECT_EQ(method(en, 2, {}), 0u);
    // "verbset nodefault": a verb subkey without a default value.
    auto k = reg_.open_key(capsule::HKEY_CURRENT_USER, L"Software\\Classes\\CLSID\\" + c2 + L"\\Verb\\0", true);
    ASSERT_TRUE(k.is_ok());
    reg_.close_key(k.value());
    EXPECT_EQ(ole("OleRegEnumVerbs", {C2, OUT}), 0x80070002u);
}

TEST_P(OleHelperTest, DispGetIDsOfNamesForwardsToTheTypeInfo) {
    OleAut32Manager oa;
    oa.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) { return invoke(fn, args, n); });
    std::vector<GuestAddr> vt(22, registry_.get_thunk_address("probe.dll", "Sink_OnViewChange").value());
    vt[0] = sink_vtbl_[0]; vt[1] = sink_vtbl_[1]; vt[2] = sink_vtbl_[2];
    vt[10] = registry_.get_thunk_address("probe.dll", "TypeInfo_GetIDsOfNames").value();
    const GuestAddr ti = new_object(vt);
    auto run = [&](GuestAddr typeinfo, u32 count) {
        cpu::CpuState c;
        if (x64()) c.init_long_mode(); else c.init_protected_mode();
        c.set_sp(kStack + 0x100);
        const u64 args[4] = {typeinfo, BUF, count, OUT};
        if (x64()) { c.gpr.rcx = args[0]; c.gpr.rdx = args[1]; c.gpr.r8 = args[2]; c.gpr.r9 = args[3]; }
        else for (u32 i = 0; i < 4; ++i) (void)memory_.write_u32(kStack + 0x104 + 4 * i, static_cast<u32>(args[i]));
        Marshaler m(memory_);
        m.attach_cpu(c);
        return oa.disp_get_ids_of_names(m);
    };
    // "dispgetids one hr=0x00000000 id0=100 forwarded_names=1 count=1 ids=1 refs=1".
    EXPECT_EQ(run(ti, 1), kSOk);
    EXPECT_EQ(seen_names_, BUF);
    EXPECT_EQ(seen_count_, 1u);
    EXPECT_EQ(seen_ids_, OUT);
    EXPECT_EQ(memory_.read_u32(OUT).value_or(0), 100u);
    EXPECT_EQ(refs_[ti], 1);
    // "dispgetids two hr=0x80020006 id0=100 id1=-1": the type info's answer.
    EXPECT_EQ(run(ti, 2), 0x80020006u);
    EXPECT_EQ(memory_.read_u32(OUT + 4).value_or(0), 0xFFFFFFFFu);
    EXPECT_EQ(run(ti, 0), kSOk);                 // "dispgetids zero ... forwarded_count=0"
    EXPECT_EQ(seen_count_, 0u);
    EXPECT_EQ(run(0, 1), kEInvalidArg);          // Learn E_INVALIDARG (Windows faults)
}


TEST_P(OleHelperTest, ShellLinkPersistenceMatchesWindows) {
    register_standins();
    char tmpl[] = "/tmp/vitreo_shelllink_load_XXXXXX";
    ASSERT_NE(::mkdtemp(tmpl), nullptr);
    const std::string root = tmpl;
    std::filesystem::create_directories(root + "/Windows/System32");
    std::ofstream(root + "/Windows/System32/notepad.exe") << "MZ...";
    std::ofstream(root + "/garbage.lnk") << std::string(0x60, 'A');
    capsule::Vfs vfs;
    ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
    mgr_.set_vfs(&vfs);

    const Guid clsid{0x00021401u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    const Guid iid_w{0x000214F9u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    const Guid iid_pf{0x0000010Bu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    const Guid iid_ps{0x00000109u, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    const GuestAddr CLS = guid_at(kData + 0x20, clsid), IW = guid_at(kData + 0x30, iid_w);
    const GuestAddr IPF = guid_at(kData + 0x50, iid_pf), IPS = guid_at(kData + 0x70, iid_ps);
    auto create = [&]() {
        EXPECT_EQ(ole("CoCreateInstance", {CLS, 0, 1, IW, OUT}), kSOk);
        return ptr(OUT);
    };
    auto qi = [&](GuestAddr obj, GuestAddr iid) {
        EXPECT_EQ(method(obj, 0, {iid, OUT2}), kSOk);
        return ptr(OUT2);
    };
    const GuestAddr S = kData + 0x1000, T = kData + 0x2000;  // string in / out buffers

    GuestAddr link = create();
    EXPECT_EQ(method(qi(link, IPF), 4, {}), kSFalse);   // "stream isdirty_fresh hr=0x00000001"
    EXPECT_EQ(method(link, 20, {wstr(S, u"C:\\Windows\\System32\\notepad.exe")}), kSOk);
    EXPECT_EQ(method(link, 11, {wstr(S, u"/a \"b c\"")}), kSOk);
    EXPECT_EQ(method(link, 7, {wstr(S, u"Probe description")}), kSOk);
    EXPECT_EQ(method(link, 9, {wstr(S, u"C:\\Windows")}), kSOk);
    EXPECT_EQ(method(link, 17, {wstr(S, u"C:\\Windows\\System32\\shell32.dll"), 3}), kSOk);
    EXPECT_EQ(method(link, 13, {0x0641}), kSOk);
    EXPECT_EQ(method(link, 15, {7}), kSOk);
    // Truncation ("trunc ..." lines).
    for (u32 i = 0; i < 8; ++i) (void)memory_.write_u16(T + 2 * i, 0x5555);
    EXPECT_EQ(method(link, 6, {T, 5}), kSOk);
    EXPECT_EQ(read_w(T), u"Prob");
    EXPECT_EQ(memory_.read_u16(T + 10).value_or(0), 0x5555);
    EXPECT_EQ(method(link, 3, {T, 5, 0, 4}), 0x8007007Au);
    EXPECT_EQ(read_w(T), u"C:\\W");
    (void)memory_.write_u16(T, 0x5555);
    EXPECT_EQ(method(link, 6, {T, 0}), kSOk);
    EXPECT_EQ(memory_.read_u16(T).value_or(0), 0x5555);

    const GuestAddr pf = qi(link, IPF);
    EXPECT_EQ(method(pf, 4, {}), kSOk);                 // "isdirty_before_save hr=0x00000000"
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(pf, 8, {OUT2}), kSFalse);          // "set getcurfile hr=0x00000001 out=NULL"
    EXPECT_EQ(ptr(OUT2), 0u);
    EXPECT_EQ(method(pf, 6, {wstr(S, u"C:\\full.lnk"), 1}), kSOk);
    EXPECT_EQ(method(pf, 4, {}), kSFalse);              // "isdirty_after_save hr=0x00000001"
    EXPECT_EQ(method(pf, 8, {OUT2}), kSOk);
    EXPECT_EQ(read_w(ptr(OUT2)), u"C:\\full.lnk");
    std::ifstream in(root + "/full.lnk", std::ios::binary);
    const std::vector<u8> file{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    ASSERT_GT(file.size(), 0x4Cu);

    // Load into a fresh link: the "full ..." getters.
    const GuestAddr loaded = create();
    const GuestAddr lpf = qi(loaded, IPF);
    EXPECT_EQ(method(lpf, 5, {wstr(S, u"C:\\full.lnk"), 0}), kSOk);
    EXPECT_EQ(method(lpf, 4, {}), kSFalse);             // "full isdirty hr=0x00000001"
    const u32 fd = kData + 0x3000;
    EXPECT_EQ(method(loaded, 3, {T, 260, fd, 0}), kSOk);
    EXPECT_EQ(read_w(T), u"C:\\Windows\\System32\\notepad.exe");
    EXPECT_EQ(read_w(fd + 44), u"notepad.exe");
    EXPECT_EQ(memory_.read_u32(fd + 32).value_or(0), 5u);   // nFileSizeLow
    EXPECT_EQ(method(loaded, 10, {T, 260}), kSOk);
    EXPECT_EQ(read_w(T), u"/a \"b c\"");
    EXPECT_EQ(method(loaded, 6, {T, 260}), kSOk);
    EXPECT_EQ(read_w(T), u"Probe description");
    EXPECT_EQ(method(loaded, 8, {T, 260}), kSOk);
    EXPECT_EQ(read_w(T), u"C:\\Windows");
    (void)memory_.write_u32(OUT2, 0);
    EXPECT_EQ(method(loaded, 16, {T, 260, OUT2}), kSOk);
    EXPECT_EQ(read_w(T), u"C:\\Windows\\System32\\shell32.dll");
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 3u);
    EXPECT_EQ(method(loaded, 12, {OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u16(OUT2).value_or(0), 0x0641);
    EXPECT_EQ(method(loaded, 14, {OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT2).value_or(0), 7u);
    EXPECT_EQ(method(lpf, 8, {OUT2}), kSOk);            // "full getcurfile hr=0x00000000"
    EXPECT_EQ(method(loaded, 19, {0, 0x1F}), kSOk);     // "resolve existing hr=0x00000000"

    // IPersistStream: Save writes the file's bytes ("same_as_file=1");
    // GetSizeMax 16384; Load consumes exactly the link ("consumed=1881 of 1881").
    const GuestAddr stream = new_object({sink_vtbl_[0], sink_vtbl_[1], sink_vtbl_[2],
        registry_.get_thunk_address("probe.dll", "Stream_Read").value(),
        registry_.get_thunk_address("probe.dll", "Stream_Write").value()});
    const GuestAddr lps = qi(loaded, IPS);
    EXPECT_EQ(method(lps, 6, {stream, 1}), kSOk);
    EXPECT_EQ(written_, file);
    (void)memory_.write_u64(OUT2, 0);
    EXPECT_EQ(method(lps, 7, {OUT2}), kSOk);
    EXPECT_EQ(memory_.read_u64(OUT2).value_or(0), 16384u);
    stream_ = file;
    stream_.insert(stream_.end(), 8, 0x7E);
    stream_pos_ = 0;
    const GuestAddr from_stream = create();
    EXPECT_EQ(method(qi(from_stream, IPS), 5, {stream}), kSOk);
    EXPECT_EQ(stream_pos_, file.size());
    EXPECT_EQ(method(from_stream, 10, {T, 260}), kSOk);
    EXPECT_EQ(read_w(T), u"/a \"b c\"");
    EXPECT_EQ(method(from_stream, 3, {T, 260, 0, 0}), kSOk);
    EXPECT_EQ(read_w(T), u"C:\\Windows\\System32\\notepad.exe");

    // Failures reset the object: "load garbage hr=0x80004005 description_after=""".
    const GuestAddr bad = create();
    const GuestAddr bpf = qi(bad, IPF);
    EXPECT_EQ(method(bad, 7, {wstr(S, u"before")}), kSOk);
    EXPECT_EQ(method(bpf, 5, {wstr(S, u"C:\\garbage.lnk"), 0}), 0x80004005u);
    EXPECT_EQ(method(bad, 6, {T, 260}), kSOk);
    EXPECT_EQ(read_w(T), u"");
    EXPECT_EQ(method(bpf, 5, {wstr(S, u"C:\\nothere.lnk"), 0}), 0x80070002u);   // "load missing"
    EXPECT_EQ(method(bpf, 5, {wstr(S, u"C:\\Windows"), 0}), 0x80070005u);       // "load dir"
    // "empty getpath ... hr=0x00000001", "empty getidlist hr=0x00000001 pidl=NULL",
    // "resolve empty hr=0x00000000", "resolve missing hr=0x00000001".
    EXPECT_EQ(method(bad, 3, {T, 260, 0, 0}), kSFalse);
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(method(bad, 4, {OUT2}), kSFalse);
    EXPECT_EQ(ptr(OUT2), 0u);
    EXPECT_EQ(method(bad, 19, {0, 0x1F}), kSOk);
    EXPECT_EQ(method(bad, 20, {wstr(S, u"C:\\vprobe_nowhere\\missing.exe")}), kSOk);
    EXPECT_EQ(method(bad, 19, {0, 0x1F}), kSFalse);

    for (GuestAddr o : {link, loaded, from_stream, bad}) (void)method(o, 2, {});
    mgr_.set_vfs(nullptr);
    std::filesystem::remove_all(root);
}

TEST_P(OleHelperTest, MarshalInterfaceMatchesWindows) {
    register_standins();
    const GuestAddr plain = new_unknown();
    const GuestAddr stream = new_object({sink_vtbl_[0], sink_vtbl_[1], sink_vtbl_[2],
        registry_.get_thunk_address("probe.dll", "Stream_Read").value(),
        registry_.get_thunk_address("probe.dll", "Stream_Write").value()});
    const GuestAddr IU = guid_at(IID, kIidUnknown);
    const GuestAddr IS = guid_at(IID + 0x10, kIidStream);
    // "sizemax plain ctx=3 ... size=184", "ctx=0 ... size=259", bad arguments untouched.
    (void)memory_.write_u32(OUT, 0xDEAD);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IU, plain, 3, 0, 0}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT).value_or(0), 184u);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IU, plain, 0, 0, 0}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT).value_or(0), 259u);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IS, plain, 3, 0, 0}), kSOk);   // "unsupported_iid ... 184"
    (void)memory_.write_u32(OUT, 0xDEAD);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IU, 0, 3, 0, 0}), kEInvalidArg);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IU, plain, 99, 0, 0}), kEInvalidArg);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IU, plain, 3, 1, 0}), kEInvalidArg);
    EXPECT_EQ(memory_.read_u32(OUT).value_or(0), 0xDEADu);
    EXPECT_EQ(refs_[plain], 1);

    // "marshal plain hr=0x00000000 refs=2", 68-byte OBJREF_STANDARD,
    // "unmarshal plain ... same=1 refs=2", "unmarshal plain_again hr=0x800401fd".
    written_.clear();
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, plain, 3, 0, 0}), kSOk);
    EXPECT_EQ(refs_[plain], 2);
    ASSERT_EQ(written_.size(), 68u);
    u32 sig = 0, flags = 0, refs = 0;
    std::memcpy(&sig, written_.data(), 4);
    std::memcpy(&flags, written_.data() + 4, 4);
    std::memcpy(&refs, written_.data() + 28, 4);
    EXPECT_EQ(sig, 0x574F454Du);
    EXPECT_EQ(flags, 1u);
    EXPECT_EQ(refs, 5u);
    stream_ = written_; stream_pos_ = 0;
    EXPECT_EQ(ole("CoUnmarshalInterface", {stream, IU, OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT2), plain);
    EXPECT_EQ(refs_[plain], 2);
    EXPECT_EQ(stream_pos_, 68u);
    (void)method(plain, 2, {});
    stream_pos_ = 0;
    set_ptr(OUT2, 0xDEAD);
    EXPECT_EQ(ole("CoUnmarshalInterface", {stream, IU, OUT2}), 0x800401FDu);
    EXPECT_EQ(ptr(OUT2), 0u);
    EXPECT_EQ(refs_[plain], 1);
    // TABLESTRONG: unmarshal twice, CoReleaseMarshalData drops the reference.
    written_.clear();
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, plain, 3, 0, 1}), kSOk);
    stream_ = written_;
    for (int i = 0; i < 2; ++i) {
        stream_pos_ = 0;
        EXPECT_EQ(ole("CoUnmarshalInterface", {stream, IU, OUT2}), kSOk) << i;
        EXPECT_EQ(refs_[plain], 3) << i;
        (void)method(plain, 2, {});
    }
    stream_pos_ = 0;
    EXPECT_EQ(ole("CoReleaseMarshalData", {stream}), kSOk);
    EXPECT_EQ(refs_[plain], 1);
    // "marshal unsupported_iid hr=0x80004002", "null_stream", "null_unk", "badctx".
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IS, plain, 3, 0, 0}), kENoInterface);
    EXPECT_EQ(ole("CoMarshalInterface", {0, IU, plain, 3, 0, 0}), kEInvalidArg);
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, 0, 3, 0, 0}), kEInvalidArg);
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, plain, 99, 0, 0}), kEInvalidArg);
    EXPECT_EQ(refs_[plain], 1);

    // Custom marshaling: "sizemax custom ... size=188"; "custom bytes=58 ...
    // flags=4 ... clsid.Data1=5a5a5a5a cbExtension=0 size=100 data="CUSTOMDATA"".
    const GuestAddr custom = new_object({
        registry_.get_thunk_address("probe.dll", "Custom_QueryInterface").value(), sink_vtbl_[1], sink_vtbl_[2]});
    const std::vector<GuestAddr> mv{registry_.get_thunk_address("probe.dll", "Custom_QueryInterface").value(),
        registry_.get_thunk_address("probe.dll", "Marshal_AddRef").value(),
        registry_.get_thunk_address("probe.dll", "Marshal_Release").value(),
        registry_.get_thunk_address("probe.dll", "Marshal_GetUnmarshalClass").value(),
        registry_.get_thunk_address("probe.dll", "Marshal_GetMarshalSizeMax").value(),
        registry_.get_thunk_address("probe.dll", "Marshal_MarshalInterface").value()};
    set_ptr(custom + 0x100, custom + 0x110);
    for (usize i = 0; i < mv.size(); ++i) set_ptr(custom + 0x110 + i * ps(), mv[i]);
    EXPECT_EQ(ole("CoGetMarshalSizeMax", {OUT, IU, custom, 3, 0, 0}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT).value_or(0), 188u);
    written_.clear();
    log_.clear();
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, custom, 3, 0, 0}), kSOk);
    EXPECT_EQ(log_, (std::vector<std::string>{"GetUnmarshalClass ctx=3", "GetMarshalSizeMax", "MarshalInterface"}));
    ASSERT_EQ(written_.size(), 58u);
    std::memcpy(&flags, written_.data() + 4, 4);
    u32 clsid1 = 0, size = 0;
    std::memcpy(&clsid1, written_.data() + 24, 4);
    std::memcpy(&size, written_.data() + 44, 4);
    EXPECT_EQ(flags, 4u);
    EXPECT_EQ(clsid1, 0x5A5A5A5Au);
    EXPECT_EQ(size, 100u);
    EXPECT_EQ(std::string(written_.begin() + 48, written_.end()), "CUSTOMDATA");
    EXPECT_EQ(refs_[custom], 1);
    // "unmarshal custom hr=0x80040154": the unmarshal class is not registered.
    stream_ = written_; stream_pos_ = 0;
    EXPECT_EQ(ole("CoUnmarshalInterface", {stream, IU, OUT2}), 0x80040154u);
}

TEST_P(OleHelperTest, ContextsHooksLinksAndStorageArgumentsMatchWindows) {
    register_standins();
    const GuestAddr IU = guid_at(IID, kIidUnknown);
    // "getcallertid hr=0x00000000 ... tid=0" outside an incoming call.
    (void)memory_.write_u32(OUT, 0xDEAD);
    EXPECT_EQ(ole("CoGetCallerTID", {OUT}), kSOk);
    EXPECT_EQ(memory_.read_u32(OUT).value_or(1), 0u);
    // "getdefaultcontext apt=-1 ... same_as_object_context=1", "apt=0 ...
    // 0x80070057", "apt=1 hr=0x800401f0" (no MTA), "apt=3 ... same=1", "apt=7 ... 0x80070057".
    ASSERT_EQ(ole("CoGetDefaultContext", {0xFFFFFFFFu, IU, OUT}), kSOk);
    ASSERT_EQ(ole("CoGetObjectContext", {IU, OUT2}), kSOk);
    EXPECT_EQ(ptr(OUT), ptr(OUT2));
    for (auto [type, hr] : std::vector<std::pair<u32, u32>>{{0, kEInvalidArg}, {1, 0x800401F0u}, {7, kEInvalidArg}}) {
        set_ptr(OUT, 0xDEAD);
        EXPECT_EQ(ole("CoGetDefaultContext", {type, IU, OUT}), hr) << type;
        EXPECT_EQ(ptr(OUT), 0u) << type;
    }
    EXPECT_EQ(ole("CoGetDefaultContext", {3, IU, OUT}), kSOk);
    EXPECT_EQ(ptr(OUT), ptr(OUT2));
    set_ptr(OUT, 0xDEAD);
    EXPECT_EQ(ole("CoGetDefaultContext", {0xFFFFFFFFu, guid_at(IID + 0x10, kIidStream), OUT}), kENoInterface);
    EXPECT_EQ(ptr(OUT), 0u);
    // "registerchannelhook hr=0x00000000 refs=2", "_again ... refs=3".
    const GuestAddr hook = new_unknown();
    const Guid ext{0x7A7A7A7Au, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}};
    EXPECT_EQ(ole("CoRegisterChannelHook", {guid_at(BUF, ext), hook}), kSOk);
    EXPECT_EQ(ole("CoRegisterChannelHook", {guid_at(BUF, ext), hook}), kSOk);
    EXPECT_EQ(refs_[hook], 3);

    // OleQueryLinkFromData: one EnumFormatEtc(DATADIR_GET); "Link Source"
    // counts only after OleInitialize ("querylink coinit_only ... 0x00000001",
    // "querylink oleinit linksource hr=0x00000000"); "querylink null hr=0x80070057".
    std::vector<GuestAddr> dv = data_vtbl_;
    dv.resize(12, registry_.get_thunk_address("probe.dll", "Sink_OnViewChange").value());
    dv[8] = registry_.get_thunk_address("probe.dll", "Data_EnumFormatEtc").value();
    const GuestAddr data = new_object(dv);
    enum_obj_ = new_object({sink_vtbl_[0], sink_vtbl_[1], sink_vtbl_[2],
                            registry_.get_thunk_address("probe.dll", "Enum_Next").value()});
    formats_ = {1, 0xC123};
    log_.clear();
    EXPECT_EQ(ole("OleQueryLinkFromData", {data}), kSFalse);
    EXPECT_EQ(log_, (std::vector<std::string>{"EnumFormatEtc dir=1"}));
    ASSERT_EQ(ole("OleInitialize", {0}), kSOk);
    EXPECT_EQ(ole("OleQueryLinkFromData", {data}), kSOk);
    formats_ = {1, 2};
    EXPECT_EQ(ole("OleQueryLinkFromData", {data}), kSFalse);
    EXPECT_EQ(refs_[enum_obj_], 1);
    const GuestAddr saved = enum_obj_;
    enum_obj_ = 0;  // "querylink enum_fails hr=0x00000001"
    EXPECT_EQ(ole("OleQueryLinkFromData", {data}), kSFalse);
    enum_obj_ = saved;
    EXPECT_EQ(ole("OleQueryLinkFromData", {0}), kEInvalidArg);
    (void)ole("OleUninitialize", {});

    // StgCreateStorageEx argument rules ("stgcreatestorageex ..." rows).
    const Guid iid_storage{0x0000000Bu, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
    const GuestAddr IST = guid_at(IID + 0x20, iid_storage);
    const GuestAddr name = wstr(KEY, u"C:\\vprobe_stg.stg");
    const u32 rwc = 0x1012;  // STGM_READWRITE | STGM_SHARE_EXCLUSIVE | STGM_CREATE
    auto stg = [&](u32 mode, u32 fmt, u32 attrs, GuestAddr opts) {
        set_ptr(OUT, 0xDEAD);
        const u32 hr = ole("StgCreateStorageEx", {name, mode, fmt, attrs, opts, 0, IST, OUT});
        EXPECT_EQ(ptr(OUT), 0u);
        return hr;
    };
    EXPECT_EQ(stg(rwc, 4, 0, 0), 0x80030057u);                 // "any"
    EXPECT_EQ(stg(rwc, 2, 0, 0), 0x80030057u);                 // "docfile_badfmt"
    EXPECT_EQ(stg(rwc, 3, 0, 0), kENoInterface);               // "file_istorage"
    EXPECT_EQ(stg(rwc, 0, 1, 0), 0x800300FFu);                 // "storage_attrs"
    EXPECT_EQ(stg(rwc, 5, 1, 0), 0x800300FFu);                 // "docfile_badattrs"
    EXPECT_EQ(stg(rwc, 5, 0x20000000u, 0), 0x80030057u);       // "docfile_nobuffering"
    (void)memory_.write_u32(BUF + 0x80, 1);                    // STGOPTIONS{usVersion 1,
    (void)memory_.write_u32(BUF + 0x84, 1024);                 //   ulSectorSize 1024}
    EXPECT_EQ(stg(rwc, 5, 0, BUF + 0x80), 0x80030057u);        // "docfile_opts1024"
    EXPECT_EQ(stg(0x1010, 5, 0, 0), 0x800300FFu);              // "docfile_read_direct"
}

// tests/oracle_data/ole_active_object_probe{32,64}.expected (x86 = x64):
// IsEqualGUID, CoDisconnectObject and oleaut32's active-object table.
TEST_P(OleHelperTest, ActiveObjectsAndDisconnectMatchWindows) {
    register_standins();
    OleAut32Manager oa;
    oa.set_thunk_registry(&registry_);
    oa.set_guest_call([this](GuestAddr fn, const u64* args, usize n, bool) { return invoke(fn, args, n); });
    auto oacall = [&](u32 (OleAut32Manager::*fn)(Marshaler&), std::initializer_list<u64> args) {
        cpu::CpuState c;
        if (x64()) c.init_long_mode(); else c.init_protected_mode();
        c.set_sp(kStack + 0x100);
        u64* regs[4] = {&c.gpr.rcx, &c.gpr.rdx, &c.gpr.r8, &c.gpr.r9};
        usize i = 0;
        for (u64 a : args) {
            if (x64()) *regs[i] = a;
            else (void)memory_.write_u32(kStack + 0x104 + 4 * i, static_cast<u32>(a));
            ++i;
        }
        Marshaler m(memory_);
        m.attach_cpu(c);
        return (oa.*fn)(m);
    };
    const Guid a{0x11111111u, 0x2222, 0x3333, {0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55}};
    const Guid b{0x11111111u, 0x2222, 0x3333, {0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x56}};
    const GuestAddr A = guid_at(IID, a), A2 = guid_at(IID + 0x10, a), B = guid_at(IID + 0x20, b);
    // "isequalguid-same 1", "-self 1", "-diff 0", "-highbit 0".
    EXPECT_EQ(ole("IsEqualGUID", {A, A2}), 1u);
    EXPECT_EQ(ole("IsEqualGUID", {A, A}), 1u);
    EXPECT_EQ(ole("IsEqualGUID", {A, B}), 0u);
    const Guid z{}, hb{0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0x80}};
    EXPECT_EQ(ole("IsEqualGUID", {guid_at(IID + 0x30, z), guid_at(IID + 0x40, hb)}), 0u);

    const GuestAddr obj = new_unknown();
    const GuestAddr stream = new_object({sink_vtbl_[0], sink_vtbl_[1], sink_vtbl_[2],
        registry_.get_thunk_address("probe.dll", "Stream_Read").value(),
        registry_.get_thunk_address("probe.dll", "Stream_Write").value()});
    const GuestAddr IU = guid_at(IID + 0x60, kIidUnknown);
    // "disconnect-null 0x80070057", "-plain 0x00000000 refs=1", "-reserved 0x80070057".
    EXPECT_EQ(ole("CoDisconnectObject", {0, 0}), 0x80070057u);
    EXPECT_EQ(ole("CoDisconnectObject", {obj, 0}), 0u);
    EXPECT_EQ(ole("CoDisconnectObject", {obj, 5}), 0x80070057u);
    EXPECT_EQ(refs_[obj], 1);
    // "marshal ... refs=2", "disconnect-marshaled 0x00000000 refs=1",
    // "unmarshal-after-disconnect 0x800401fd out=null refs=1".
    written_.clear();
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, obj, 0, 0, 0}), 0u);
    EXPECT_EQ(refs_[obj], 2);
    EXPECT_EQ(ole("CoDisconnectObject", {obj, 0}), 0u);
    EXPECT_EQ(refs_[obj], 1);
    stream_ = written_;
    stream_pos_ = 0;
    set_ptr(OUT2, 0x1234);
    EXPECT_EQ(ole("CoUnmarshalInterface", {stream, IU, OUT2}), 0x800401FDu);
    EXPECT_EQ(ptr(OUT2), 0u);
    EXPECT_EQ(refs_[obj], 1);
    // TABLESTRONG: "disconnect-tablestrong 0x00000000 refs=1",
    // "unmarshal-tablestrong-after-disconnect 0x800401fd",
    // "releasemarshaldata-after-disconnect 0x00000000 refs=1".
    written_.clear();
    EXPECT_EQ(ole("CoMarshalInterface", {stream, IU, obj, 0, 0, 1}), 0u);
    EXPECT_EQ(refs_[obj], 2);
    EXPECT_EQ(ole("CoDisconnectObject", {obj, 0}), 0u);
    EXPECT_EQ(refs_[obj], 1);
    stream_ = written_;
    stream_pos_ = 0;
    EXPECT_EQ(ole("CoUnmarshalInterface", {stream, IU, OUT2}), 0x800401FDu);
    stream_pos_ = 0;
    EXPECT_EQ(ole("CoReleaseMarshalData", {stream}), 0u);
    EXPECT_EQ(refs_[obj], 1);

    // "getactive-none 0x800401e3 out=null".
    set_ptr(OUT, 0x1234);
    EXPECT_EQ(oacall(&OleAut32Manager::get_active_object, {A, 0, OUT}), 0x800401E3u);
    EXPECT_EQ(ptr(OUT), 0u);
    // "register-strong 0x00000000 regzero=0 refs=2", "getactive-strong
    // 0x00000000 same=1 refs=3", "getactive-other 0x800401e3 out=null",
    // "getactive-reserved 0x00000000 same=1".
    (void)memory_.write_u32(OUT2, 0x7777);
    EXPECT_EQ(oacall(&OleAut32Manager::register_active_object, {obj, A, 0, OUT2}), 0u);
    const u32 strong = memory_.read_u32(OUT2).value();
    EXPECT_NE(strong, 0u);
    EXPECT_EQ(refs_[obj], 2);
    EXPECT_EQ(oacall(&OleAut32Manager::get_active_object, {A2, 0, OUT}), 0u);
    EXPECT_EQ(ptr(OUT), obj);
    EXPECT_EQ(refs_[obj], 3);
    (void)method(obj, 2, {});
    set_ptr(OUT, 0x1234);
    EXPECT_EQ(oacall(&OleAut32Manager::get_active_object, {B, 0, OUT}), 0x800401E3u);
    EXPECT_EQ(ptr(OUT), 0u);
    EXPECT_EQ(oacall(&OleAut32Manager::get_active_object, {A, 1, OUT}), 0u);
    EXPECT_EQ(ptr(OUT), obj);
    (void)method(obj, 2, {});
    // "register-weak-second 0x000401e7 refs=2", "revoke-strong 0x00000000
    // refs=1", "revoke-weak 0x00000000 refs=1", "revoke-again 0x80070057",
    // "revoke-zero 0x80070057".
    EXPECT_EQ(oacall(&OleAut32Manager::register_active_object, {obj, A, 1, OUT2 + 8}), 0x000401E7u);
    const u32 weak = memory_.read_u32(OUT2 + 8).value();
    EXPECT_EQ(refs_[obj], 2);
    EXPECT_EQ(oacall(&OleAut32Manager::revoke_active_object, {strong, 0}), 0u);
    EXPECT_EQ(refs_[obj], 1);
    EXPECT_EQ(oacall(&OleAut32Manager::revoke_active_object, {weak, 0}), 0u);
    EXPECT_EQ(refs_[obj], 1);
    EXPECT_EQ(oacall(&OleAut32Manager::revoke_active_object, {weak, 0}), 0x80070057u);
    EXPECT_EQ(oacall(&OleAut32Manager::revoke_active_object, {0, 0}), 0x80070057u);
    // "register-flags2 0x00000000 refs=2" (any flags but WEAK are strong),
    // "revoke-flags2 0x00000000 refs=1", "register-null-unk 0x80070057 reg=0x7777".
    EXPECT_EQ(oacall(&OleAut32Manager::register_active_object, {obj, B, 2, OUT2}), 0u);
    EXPECT_EQ(refs_[obj], 2);
    EXPECT_EQ(oacall(&OleAut32Manager::revoke_active_object, {memory_.read_u32(OUT2).value(), 0}), 0u);
    EXPECT_EQ(refs_[obj], 1);
    (void)memory_.write_u32(OUT2, 0x7777);
    EXPECT_EQ(oacall(&OleAut32Manager::register_active_object, {0, B, 0, OUT2}), 0x80070057u);
    EXPECT_EQ(memory_.read_u32(OUT2).value(), 0x7777u);

    // Without an apartment: "disconnect-uninit 0x800401f0", "disconnect-null-uninit
    // 0x80070057", "getactive-uninit 0x800401f0 out=untouched", "register-uninit 0x800401f0".
    mgr_.co_uninitialize();
    EXPECT_EQ(ole("CoDisconnectObject", {obj, 0}), 0x800401F0u);
    EXPECT_EQ(ole("CoDisconnectObject", {0, 0}), 0x80070057u);
    set_ptr(OUT, 0x1234);
    EXPECT_EQ(oacall(&OleAut32Manager::get_active_object, {A, 0, OUT}), 0x800401F0u);
    EXPECT_EQ(ptr(OUT), 0x1234u);
    (void)memory_.write_u32(OUT2, 0x7777);
    EXPECT_EQ(oacall(&OleAut32Manager::register_active_object, {obj, A, 0, OUT2}), 0x800401F0u);
    EXPECT_EQ(memory_.read_u32(OUT2).value(), 0x7777u);
    EXPECT_EQ(refs_[obj], 1);
}

INSTANTIATE_TEST_SUITE_P(Bitness, OleHelperTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
