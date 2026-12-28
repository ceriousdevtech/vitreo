// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file tsf.hpp
/// @brief The Text Services Framework manager of msctf.dll: the classes
/// CoCreateInstance and the TF_Create* exports hand out (thread manager,
/// input processor profiles, category, display attribute and language bar
/// managers) and the objects reached from them.
///
/// Contract: Learn "Text Services Framework", the Windows SDK's msctf.idl,
/// ctfutb.idl and textstor.idl, and the Windows 11 x86/x64 measurements in
/// tests/oracle_data/msctf_tsf_probe{32,64}.expected
/// (tools/oracle_probe/msctf_tsf_probe.cpp, msctf_tsf_run.sh).
///
/// What a machine without a text service (an IME) shows is complete: Vitreo
/// loads no text services, so keystrokes are never eaten, no composition
/// starts and nothing but the application writes to a document. The calls only
/// a text service can make use of (registration, writing through a range or a
/// property, compositions, embedded objects, mouse sinks) fail and report
/// themselves UNIMPLEMENTED.

#include "winapi/com/ole32/com_core.hpp"
#include "winapi/core/thunk_registry.hpp"

#include <memory>
#include <optional>

namespace vitreo::winapi::inline msctf {

/// The state behind msctf's objects, one per ComCoreManager (kept in its
/// tsf_state_slot()).
class Tsf;

[[nodiscard]] std::shared_ptr<Tsf> tsf_of(ComCoreManager& com);

/// CoCreateInstance / CoGetClassObject for msctf's classes; nullopt for any
/// other CLSID.
[[nodiscard]] std::optional<u32> tsf_create_instance(Tsf& tsf, Marshaler& m, const Guid& clsid,
                                                     GuestAddr outer, const Guid& iid, GuestAddr ppv);
[[nodiscard]] std::optional<u32> tsf_get_class_object(Tsf& tsf, Marshaler& m, const Guid& clsid,
                                                      const Guid& iid, GuestAddr ppv);

/// A window of the calling thread got (@p gained) or lost the keyboard focus;
/// @p other is the window on the other side of the change, or 0. Drives
/// ITfThreadMgr::AssociateFocus and ITfThreadFocusSink. @p m needs an attached
/// CPU state for the guest's bitness.
void tsf_window_focus_changed(Tsf& tsf, Marshaler& m, u32 hwnd, bool gained, u32 other);

/// Whether tsf_window_focus_changed has anything to do on this thread.
[[nodiscard]] bool tsf_thread_has_manager(Tsf& tsf);

/// The TF_* exports and the objects' methods (Vitreo_<Interface>_<Method>).
void append_tsf_thunks(DllExports& exports, ComCoreManager& com);

} // namespace vitreo::winapi::msctf
