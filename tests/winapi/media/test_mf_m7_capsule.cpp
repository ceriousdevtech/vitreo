// SPDX-License-Identifier: LGPL-2.1-only
//
// CoCreateInstance(CLSID_CMSH264DecoderMFT)
// through ole32's real activation path (ComCoreManager: HKCR\CLSID\{clsid}\
// InprocServer32 in the process's registry view, LoadLibrary of the named server
// through the ModuleManager, its DllGetClassObject, the factory's
// CreateInstance) over the capsule registry the gate seeds. Recorded mf_m7_probe
// "inproc": REG_SZ C:\Windows\System32\msmpeg2vdec.dll (64-bit view) and
// C:\Windows\SysWOW64\msmpeg2vdec.dll (32-bit view).
#include "mf_m7_live_fixture.hpp"

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/media/mf_inproc_classes.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_video_decoder.hpp"
#include "winapi/media/media_iids.hpp"

#include <algorithm>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kClsctxInprocServer = 0x1;
constexpr u32 kRegdbClassNotReg = 0x80040154u;  // REGDB_E_CLASSNOTREG (winerror.h)
// IID_IMFTransform (mftransform.h).
constexpr MfGuid kIidIMFTransform = kIID_IMFTransform;

class MfM7Capsule : public MfM7LiveFixture {
protected:
    void SetUp() override {
        MfM7LiveFixture::SetUp();
        fixture_registry.set_wow64_process(!is64);
        com.set_registry(&fixture_registry);
        com.set_thunk_registry(&thunks);
        com.set_guest_call([this](GuestAddr fn, const u64* a, usize n, bool is64_) -> u64 {
            EXPECT_EQ(is64_, is64);
            auto h = thunks.resolve_handler(fn);
            if (h.is_err()) {
                ADD_FAILURE() << "guest call to a non-thunk 0x" << std::hex << fn;
                return 0x80004001u;
            }
            cpu::CpuState c;
            if (is64_) c.init_long_mode(); else c.init_protected_mode();
            c.gpr.rsp = call_stack + 0x3F00;
            Marshaler tm(memory);
            tm.attach_cpu(c);
            place_args_on(c, std::vector<u64>(a, a + n));
            (*h.value())(tm);
            return is64_ ? c.gpr.rax : (c.gpr.rax & 0xFFFFFFFFu);
        });
        call_stack = alloc(0x4000);
        com_exports = create_com_core_thunks(com);
        (void)com.co_initialize();
    }
    void TearDown() override {
        com.set_module_manager(nullptr);
        MfM7LiveFixture::TearDown();
    }
    /// The gate's modules as register_all_dlls registers them, visible to
    /// LoadLibrary (the in-process servers by file name).
    void register_servers() {
        for (const char* dll : {"msmpeg2vdec.dll"}) {
            DllExports copy = modules.at(dll);
            ASSERT_TRUE(thunks.register_dll(dll, std::move(copy)).is_ok());
        }
        loader = std::make_unique<ModuleManager>(thunks);
        loader->set_main_module(is64 ? 0x140000000ull : 0x00400000u, "C:\\Games\\player.exe", 0, 0);
        com.set_module_manager(loader.get());
    }
    u32 co_create(const MfGuid& clsid, const MfGuid& iid, GuestAddr out) {
        auto e = std::find_if(com_exports.entries.begin(), com_exports.entries.end(),
                              [](const ExportEntry& x) { return x.name == "CoCreateInstance"; });
        if (e == com_exports.entries.end()) {
            ADD_FAILURE() << "ole32 has no CoCreateInstance";
            return 0xDEADBEEF;
        }
        place_args_on(cpu, {put_guid(clsid), 0, kClsctxInprocServer, put_guid(iid), out});
        e->handler(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    }
    std::wstring server_key() const {
        return L"SOFTWARE\\Classes\\CLSID\\" + mf_clsid_key_text(mft::CLSID_CMSH264DecoderMFT) + L"\\InprocServer32";
    }

    GuestAddr call_stack{0};
    HandleTable handles;
    VirtualMemoryManager vmm{memory};
    HeapManager heap{vmm, memory, handles};
    ComTaskMemoryManager task{heap};
    ComCoreManager com{task};
    DllExports com_exports;
    std::unique_ptr<ModuleManager> loader;
};

// Each bitness resolves its own registry view's server and
// gets the host H.264 decoder.
TEST_P(MfM7Capsule, CoCreateInstanceReachesMsmpeg2vdec) {
    load_modules(true);
    register_servers();
    const GuestAddr out = out_ptr();
    ASSERT_EQ(co_create(mft::CLSID_CMSH264DecoderMFT, kIidIMFTransform, out), 0u);
    const GuestAddr t = static_cast<GuestAddr>(rd_ptr(out));
    ASSERT_NE(t, 0u);
    EXPECT_TRUE(mgr.table().find_as<MfVideoDecoderMft>(t));
    (void)mgr.table().release(marshaler, t);

    // Only the process's own view is consulted: removing the other view's
    // value changes nothing; removing its own makes the class unregistered.
    MfRegistry& reg = *mgr.services().registry;
    EXPECT_EQ(reg.delete_value(server_key(), L"", /*wow32=*/is64), 0u);
    const GuestAddr out2 = out_ptr();
    EXPECT_EQ(co_create(mft::CLSID_CMSH264DecoderMFT, kIidIMFTransform, out2), 0u);
    if (const GuestAddr t2 = static_cast<GuestAddr>(rd_ptr(out2))) (void)mgr.table().release(marshaler, t2);
    EXPECT_EQ(reg.delete_value(server_key(), L"", /*wow32=*/!is64), 0u);
    const GuestAddr out3 = out_ptr();
    EXPECT_EQ(co_create(mft::CLSID_CMSH264DecoderMFT, kIidIMFTransform, out3), kRegdbClassNotReg);
    EXPECT_EQ(rd_ptr(out3), 0u);
}

// A capsule seeded with the gate on and then run with VITREO_WS8=0
// answers CoCreateInstance as with the gate off.
TEST_P(MfM7Capsule, KillSwitchUnseedsTheClass) {
    load_modules(true);
    register_servers();
    bring_up_media_foundation(mgr, *mgr.services().registry, false);
    const GuestAddr out = out_ptr();
    EXPECT_EQ(co_create(mft::CLSID_CMSH264DecoderMFT, kIidIMFTransform, out), kRegdbClassNotReg);
    EXPECT_EQ(rd_ptr(out), 0u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7Capsule, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace
