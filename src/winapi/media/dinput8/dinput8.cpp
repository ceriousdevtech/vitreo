/// @file dinput8.cpp
/// @brief DINPUT8.DLL entry-point contracts.

#include "winapi/media/dinput8/dinput8.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

namespace vitreo::winapi::inline dinput8 {
namespace {

void dinput8_DirectInput8Create(Marshaler& m, DirectInputManager& manager) {
    const GuestAddr instance = m.arg_ptr(0);
    const u32 version = static_cast<u32>(m.arg(1));
    const GuestAddr iid = m.arg_ptr(2);
    const GuestAddr output = m.arg_ptr(3);
    const GuestAddr outer = m.arg_ptr(4);

    const u32 hr = manager.direct_input8_create_initialized(
        instance, version, iid, output, outer, m.cpu_is_64bit());
    VITREO_TRACE(
        "[dinput8] DirectInput8Create instance=0x%llx version=0x%x "
        "riid=0x%llx output=0x%llx outer=0x%llx -> 0x%08x\n",
        static_cast<unsigned long long>(instance), version,
        static_cast<unsigned long long>(iid),
        static_cast<unsigned long long>(output),
        static_cast<unsigned long long>(outer), hr);
    m.set_return(hr);
}

constexpr ExportRow<DirectInputManager> kDinput8Exports[] = {
    row<DirectInputManager, dinput8_DirectInput8Create>("DirectInput8Create", 0, 20),
};

} // namespace

DllExports create_dinput8_thunks(DirectInputManager& manager) {
    DllExports exports;
    append_rows(exports, kDinput8Exports, manager);
    return exports;
}

} // namespace vitreo::winapi::dinput8
