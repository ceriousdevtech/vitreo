# ------------------------------------------------------------------------------
# Vitreo Tests
# ------------------------------------------------------------------------------
#
# Tests are split by the production target they exercise, so that linking is
# evidence: a test binary that cannot link without the whole runtime is telling
# you the module under test is not independently usable.
#
# When adding a test, put it in the narrowest binary that can link it. If it
# does not link, prefer fixing the dependency over widening DEPS -- see plan
# section 6.1 and cmake/VitreoModule.cmake.
#
# Test names are stable across this split.

include(GoogleTest)

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_system_dll_dependencies.py")
    add_test(NAME vitreo_system_dll_dependencies_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_system_dll_dependencies.py --check)
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_typeinfo_layout.py")
    add_test(NAME vitreo_typeinfo_layout_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_typeinfo_layout.py --check)
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_typeinfo_bitness.py")
    add_test(NAME vitreo_typeinfo_bitness_oracle
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_typeinfo_bitness.py
                --vitreo $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_typeinfo_bitness_oracle PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "oracle;oleaut32" TIMEOUT 180)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_typeinfo_invoke.py")
    # ITypeInfo::Invoke / DispInvoke / DispCallFunc: the winoracle probe run
    # under Vitreo must reproduce tests/oracle_data/typeinfo_invoke_probe.*.
    add_test(NAME vitreo_typeinfo_invoke_probe
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_typeinfo_invoke.py
                --vitreo $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_typeinfo_invoke_probe PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "oleaut32" TIMEOUT 300)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/gen_crypt_oid_info.py")
    # crypt32's OID information table is generated from Windows' own
    # (tests/oracle_data/crypt_oid_info_probe*.expected); fail when stale.
    add_test(NAME vitreo_crypt_oid_info_table_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/gen_crypt_oid_info.py --check)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_guest_probe.py")
    # The way programs show animated GIFs with Direct2D: the WIC GIF decoder,
    # compatible render targets with bitmap copies, and clips, outlines and
    # bitmaps with fractional edges. Compared with tests/oracle_data, x64 and
    # x86. Skips without mingw-w64.
    set(VITREO_GUEST_PROBE python3
        ${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_guest_probe.py
        --vitreo $<TARGET_FILE:vitreo>)
    add_test(NAME vitreo_wic_gif_probe
        COMMAND ${VITREO_GUEST_PROBE} --probe wic_gif_probe
                --libs "windowscodecs ole32 shlwapi oleaut32 uuid")
    foreach(probe d2d1_compatible_target_probe d2d1_clip_probe)
        add_test(NAME vitreo_${probe}
            COMMAND ${VITREO_GUEST_PROBE} --probe ${probe}
                    --libs "d2d1 ole32 gdi32 uuid" --tolerance 1
                    --variant software: --variant hardware:)
    endforeach()
    set_tests_properties(vitreo_wic_gif_probe vitreo_d2d1_compatible_target_probe
        vitreo_d2d1_clip_probe PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "ole32;d2d1" TIMEOUT 300)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_syslink_dialog.py")
    # SetDlgItemText / SetWindowText / WM_SETTEXT on a dialog-template SysLink
    # (subclassed and not) must reproduce tests/oracle_data/syslink_dialog_probe*.
    add_test(NAME vitreo_syslink_dialog_probe
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/oracle_probe/check_syslink_dialog.py
                --vitreo $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_syslink_dialog_probe PROPERTIES
        SKIP_RETURN_CODE 77 LABELS "user32;comctl32" TIMEOUT 300)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/architecture/check_platform_abstraction.py")
    add_test(
        NAME vitreo_platform_abstraction_guard
        COMMAND python3
                ${CMAKE_SOURCE_DIR}/tools/architecture/check_platform_abstraction.py
    )
endif()

# HRESULT_FROM_WIN32 is written only in include/vitreo/hresult.hpp.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/architecture/check_hresult_from_win32_sites.py")
    add_test(
        NAME vitreo_hresult_from_win32_single_home
        COMMAND python3
                ${CMAKE_SOURCE_DIR}/tools/architecture/check_hresult_from_win32_sites.py
    )
endif()

# Case folds go through vitreo/case_fold.hpp; hand-written copies only shrink.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/architecture/check_ascii_case_sites.py")
    add_test(
        NAME vitreo_ascii_case_sites_ratchet
        COMMAND python3
                ${CMAKE_SOURCE_DIR}/tools/architecture/check_ascii_case_sites.py
                --baseline ${CMAKE_SOURCE_DIR}/tools/architecture/ascii_case_sites_baseline.json
    )
endif()

# "Now" as a FILETIME is read only through vitreo/filetime.hpp.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/architecture/check_filetime_now_sites.py")
    add_test(
        NAME vitreo_filetime_now_single_home
        COMMAND python3
                ${CMAKE_SOURCE_DIR}/tools/architecture/check_filetime_now_sites.py
    )
endif()

# UTF-8 is decoded through utf8_to_utf16_lossy/_strict; hand-written copies only shrink.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/architecture/check_utf8_decoder_sites.py")
    add_test(
        NAME vitreo_utf8_decoder_sites_ratchet
        COMMAND python3
                ${CMAKE_SOURCE_DIR}/tools/architecture/check_utf8_decoder_sites.py
                --baseline ${CMAKE_SOURCE_DIR}/tools/architecture/utf8_decoder_sites_baseline.json
    )
endif()

# ------------------------------------------------------------------------------
# ISA completeness gates
# ------------------------------------------------------------------------------
#
# Two separate things, because they fail for different reasons.
#
# The hard-gap gate is a CORRECTNESS gate: every instruction our synthetic
# CPUID advertises must be decodable and executable. A gap here means a guest
# that probes CPUID, gets a yes, and then takes #UD.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/isa_audit.py")
    add_test(
        NAME vitreo_isa_no_hard_gaps
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/isa_audit.py --fail-on-hard-gap
    )
endif()

# Default device validation must run without an enable flag. The explicit
# diagnostic opt-out is checked in a separate process (policy is cached).
add_test(
    NAME vitreo_d3d12_default_tests
    COMMAND ${CMAKE_COMMAND} -E env --unset=VITREO_D3D12
        $<TARGET_FILE:vitreo_winapi_tests> --gtest_filter=*D3D12Test*:D3D12Gate.DeviceCreationIsAvailableByDefault
)
add_test(
    NAME vitreo_d3d12_disabled_tests
    COMMAND ${CMAKE_COMMAND} -E env VITREO_D3D12=0
        $<TARGET_FILE:vitreo_winapi_tests> --gtest_filter=D3D12Gate.ExplicitDisableReportsUnsupportedAndClearsOutput
)

# D3D10 devices are on by default; the VITREO_D3D10=0 opt-out is only
# reachable with the variable set, so its test runs here.
add_test(
    NAME vitreo_d3d10_disabled_tests
    COMMAND $<TARGET_FILE:vitreo_winapi_tests>
            --gtest_filter=D3D10ModuleTest.OptOutRefusesDevicesAsUnsupported
)
set_tests_properties(vitreo_d3d10_disabled_tests PROPERTIES
    ENVIRONMENT "VITREO_D3D10=0"
)

# D3D11 vtable stdcall-cleanup gate.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_api_set_hosts.py")
    add_test(
        NAME vitreo_api_set_hosts_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_api_set_hosts.py --check
    )
endif()
add_test(
    NAME vitreo_crt_ucrt_s5_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/msvcrt/oracle/gen_crt_ucrt_s5_oracle.py --check
)
add_test(
    NAME vitreo_crt_ucrt_s6_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/msvcrt/oracle/gen_crt_ucrt_s6_oracle.py --check
)
add_test(
    NAME vitreo_crt_m1a_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/msvcrt/oracle/gen_crt_m1a_oracle.py --check
)
add_test(
    NAME vitreo_crt_m1b_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/msvcrt/oracle/gen_crt_m1b_oracle.py --check
)
add_test(
    NAME vitreo_crt_m1c_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/msvcrt/oracle/gen_crt_m1c_oracle.py --check
)
add_test(
    NAME vitreo_ntdll_crt_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/ntdll/oracle/gen_ntdll_crt_oracle.py --check
)
add_test(
    NAME vitreo_rtl_upcase_runs_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/ntdll/oracle/gen_rtl_upcase_runs.py --check
)
add_test(
    NAME vitreo_dxgi_format_traits_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/graphics/oracle/gen_dxgi_format_traits.py --check
)
add_test(
    NAME vitreo_pfx_is_pfx_blob_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/winapi/crypt32/oracle/gen_pfx_is_pfx_blob_oracle.py --check
)
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/gen_gdi_tables.py")
    add_test(
        NAME vitreo_gdi_tables_oracle_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/oracle_probe/gen_gdi_tables.py --check
    )
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/gen_shell_inbox_associations.py")
    add_test(
        NAME vitreo_shell_inbox_associations_oracle_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/oracle_probe/gen_shell_inbox_associations.py --check
    )
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/gen_setup_classes.py")
    add_test(
        NAME vitreo_setup_classes_oracle_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/oracle_probe/gen_setup_classes.py --check
    )
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_rtl_utf8_oracle.py")
    add_test(
        NAME vitreo_rtl_utf8_oracle_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_rtl_utf8_oracle.py --check
    )
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_cert_usage_oracle.py")
    add_test(
        NAME vitreo_cert_usage_oracle_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_cert_usage_oracle.py --check
    )
endif()
foreach(_contract_generator IN ITEMS
        crt_compare_oracle crt_stat_oracle crt_exports crt_dependencies_sdk msi_record_read_exports
        icmp_contract_constants ip_interface_contract_constants
        crt_errno_oracle crt_winmain_oracle crt_itoa_oracle sync_access_oracle thread_query_oracle thread_times_oracle thread_description_oracle
        msi_product_exports if_row2_contract ip_compartment_contract
        d3d11_format_oracle d3d12_feature_layout post_message_policy
        user32_case_table keyboard_layout iphlp_adapter_contract wasapi_services_contract
        audio_capture_contract propkey_names)
    if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_${_contract_generator}.py")
        add_test(
            NAME vitreo_${_contract_generator}_audit
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_${_contract_generator}.py --check
        )
        set_tests_properties(vitreo_${_contract_generator}_audit PROPERTIES
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    endif()
endforeach()

#
# Every entry in d3d11_stdcall.hpp is how many bytes an x86 stdcall callee pops
# for one vtable slot. A wrong entry corrupts the guest stack on every call to
# that method and cannot fail visibly: the method returns normally and the damage
# surfaces later, elsewhere. d3d9 asserts its whole table; d3d11 did not, and an
# audit found 31 wrong entries in the context table and 2 in the device table --
# four of them on methods the frontend implements.
#
# Checks the tables against the mingw-w64 SDK headers, which come from the same
# IDL as the Windows SDK. Passes with a notice when they are not installed.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_d3d11_vtables.py")
    add_test(
        NAME vitreo_d3d11_vtable_stdcall
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_d3d11_vtables.py
    )
endif()

# The D3D12 guest struct layouts (x86 and x64 member offsets the frontend
# reads) regenerated from the SDK headers with clang and compared with the
# committed src/winapi/graphics/d3d12/d3d12_layouts.hpp.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/gen_d3d12_layouts.py")
    add_test(
        NAME vitreo_d3d12_layouts_match_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/gen_d3d12_layouts.py
    )
endif()

# Every hand-written GUID constant (GuidBytes IID_*) in src/winapi against the
# SDK headers. A wrong byte makes QueryInterface for that interface fail
# forever, silently; 12 were wrong (IDXGIResource1, ID3D11ComputeShader, ten
# IDirect3D*9) when this was added. Passes with a notice without the headers.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_guid_constants.py")
    add_test(
        NAME vitreo_guid_constants_match_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_guid_constants.py
    )
endif()

# The Media Foundation export table (every mfplat/mf/mfreadwrite/evr/dxva2
# name the SDK import libraries publish, with x86 stdcall bytes) against the
# mingw-w64 import libraries, which derive from the same .def contract. A name
# missing from the table lands on the missing-export stub, whose 0xFFFFFFFF
# reads as success to BOOL callers. Passes with a notice without mingw.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/gen_mf_export_table.py")
    add_test(
        NAME vitreo_mf_export_table_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/gen_mf_export_table.py --check
    )
endif()

# The D3D11 query constants (D3D11_QUERY, the query/GetData flag bits, the
# primitive topologies the pipeline statistics count with) and the vtable slots
# SetPredication suppresses, against the SDK headers and Learn's list. The
# per-stream stream-output values were typed in the wrong order, so
# SO_OVERFLOW_PREDICATE_STREAM0 was built as a statistics object with every
# test agreeing. Passes with a notice without the headers.
# The critical-section flag byte and RTL_CRITICAL_SECTION /
# RTL_CRITICAL_SECTION_DEBUG layouts (x86 and x64), every nt_status::STATUS_*
# and every error_codes::ERROR_* the SDK defines, compiled against the
# mingw-w64 headers. STATUS_INVALID_FILE_FOR_SECTION was typed 0xC000001E
# (ntstatus.h: 0xC0000020) when this was added. Passes with a notice without
# the mingw cross compilers.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_critical_section_constants.py")
    add_test(
        NAME vitreo_sync_constants_match_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_critical_section_constants.py
    )
endif()

# winmm mmio*/aux* constants and MMIOINFO/MMCKINFO/AUXCAPS layouts against
# the mingw-w64 SDK headers, both bitnesses.
# comctl32 prsht_contract.hpp is generated from the SDK prsht.h / CommCtrl.h
# constants and the MSVC-measured x86/x64 layouts; it must match them.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/generate_prsht_contract.py")
    add_test(NAME vitreo_prsht_contract_matches_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/generate_prsht_contract.py --check)
endif()

# Property sheets and wizards (comctl32 PropertySheet / CreatePropertySheetPage,
# every PSM_* message, PSN_* order, frame layout) compared with the Windows
# recording, x64 and x86. Skips without mingw-w64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_propsheet_frame_probe.py")
    add_test(NAME vitreo_property_sheet_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_propsheet_frame_probe.py $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_property_sheet_matches_windows PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_winmm_mmio_constants.py")
    add_test(
        NAME vitreo_winmm_mmio_constants_match_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_winmm_mmio_constants.py
    )
endif()

# MCI constants (mci_constants.inc) regenerate byte-for-byte from the SDK.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/gen_mci_constants.py")
    add_test(
        NAME vitreo_mci_constants_match_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/gen_mci_constants.py --check
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_d3d11_query_constants.py")
    add_test(
        NAME vitreo_d3d11_query_constants_match_sdk
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_d3d11_query_constants.py
    )
endif()

# The translator hand-declares the SPIR-V opcodes it emits, and a MISSING entry
# silently shifts every value below it -- the emitted module then asks for a
# different instruction that is still perfectly valid, so SPIRV-Cross, the
# Metal compiler and the GPU all comply. Omitting OpAtomicISub (235) that way
# made 7 of the 9 SM5 atomics emit the wrong operation (atomic AND became an
# unsigned MAX) with every test green. Checks the tables against the SPIR-V
# header glslang vendors into the build tree, so the checker cannot share a
# mistake with the emitter. Passes with a notice when no build tree is present.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_spirv_constants.py")
    add_test(
        NAME vitreo_spirv_constants_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_spirv_constants.py
    )
endif()

# The same for the DXBC side: every SM5 opcode number the translator declares
# that fxc was measured encoding (the atomic and double-precision probes).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_dxbc_opcodes.py")
    add_test(
        NAME vitreo_dxbc_opcodes_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_dxbc_opcodes.py
    )
endif()

# And the shader model 5.1 declaration layout (ranges, spaces, flag bits, the
# 40-byte RDEF record) the parser reads, decoded from fxc output and compared
# with fxc's own /Fc listing.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/audit_dxbc_sm51_declarations.py")
    add_test(
        NAME vitreo_dxbc_sm51_declarations_audit
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/audit_dxbc_sm51_declarations.py
    )
endif()

# An exception no handler takes on a WORKER thread's start routine: the
# top-level filter runs on that thread, then the whole process ends with the
# exception code and no DLL_THREAD_DETACH / DLL_PROCESS_DETACH. The probe runs
# under Vitreo and is compared with its Windows recording, x64 and x86. Vitreo
# used to end only the thread, run its detach callbacks, free its stack and
# let the process run on (Spotify's CEF renderer). Passes with a notice
# without the mingw cross compilers.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_unhandled_thread_probe.py")
    add_test(
        NAME vitreo_unhandled_thread_exception_ends_process
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_unhandled_thread_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# VITREO_SCOPED_ENV must reach the runtime knobs that are read once, while the
# image starts (VITREO_JIT_MAP is the witness), or say loudly that it did not.
# It printed "scoped env: VITREO_JIT_MAP=1" and did nothing on every Chromium
# renderer. A real guest under the real runtime; skips without the mingw-w64
# cross compiler. The process-level contract is also covered, without a guest,
# by ScopedEnvironmentProcess.* in vitreo_platform_tests.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_scoped_env.py")
    add_test(
        NAME vitreo_scoped_env_reaches_startup_knobs
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_scoped_env.py
                $<TARGET_FILE:vitreo>
    )
    set_tests_properties(vitreo_scoped_env_reaches_startup_knobs PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()

# The persistent translation store (VITREO_TRANSLATION_STORE=warm) leaves
# guest output unchanged across off / cold / warm / verify / corrupt /
# patched-image runs of real x64 and x86 guests. Skips without mingw-w64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_translation_store.py")
    add_test(
        NAME vitreo_translation_store_cold_warm_equivalence
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_translation_store.py
                $<TARGET_FILE:vitreo>
    )
    set_tests_properties(vitreo_translation_store_cold_warm_equivalence PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 900)
endif()

# x64 __C_specific_handler (ntdll and the UCRT) runs __except filters and
# __finally blocks from the scope table as Windows does, compared with the
# Windows recording. Skips without clang or mingw-w64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_c_specific_handler_probe.py")
    add_test(
        NAME vitreo_c_specific_handler_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_c_specific_handler_probe.py
                $<TARGET_FILE:vitreo>
    )
    set_tests_properties(vitreo_c_specific_handler_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()

# x64 RtlUnwind / RtlUnwindEx called from ordinary code (vcruntime longjmp's
# STATUS_LONGJUMP unwind through kernel32 and ntdll, __finally and a collided
# unwind on the way, a NULL-record RtlUnwindEx, an exit unwind), compared with
# the Learn-derived expectation. Skips without clang or mingw-w64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_rtl_unwind64_probe.py")
    add_test(
        NAME vitreo_rtl_unwind64_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_rtl_unwind64_probe.py
                $<TARGET_FILE:vitreo>
    )
    set_tests_properties(vitreo_rtl_unwind64_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 600)
endif()

# x64 direct branches across chained RUNTIME_FUNCTION ranges, and x86 exports.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_virtual_unwind_chain_branches_probe.py")
    add_test(NAME vitreo_virtual_unwind_chain_branches_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_virtual_unwind_chain_branches_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_virtual_unwind_chain_branches_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 80)
endif()

# x64 RtlUnwindEx caller-owned CONTEXT.Rax, including exception handlers and
# host callbacks, compared with a native Windows recording. This API's x86
# counterpart is RtlUnwind, which has no caller-owned CONTEXT parameter.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_unwind_context_output_probe.py")
    add_test(NAME vitreo_unwind_context_output_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_unwind_context_output_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_unwind_context_output_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 90)
endif()

# GdiEntry13 export ordinal and LastError against Windows recordings, plus
# the documented display-mode change counter, on x64 and x86.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_gdi_entry13_probe.py")
    add_test(NAME vitreo_gdi_entry13_display_counter
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_gdi_entry13_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_gdi_entry13_display_counter PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 150)
endif()

# FindMimeFromData export and behavior compared to real Windows, x86 and x64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_find_mime_from_data_probe.py")
    add_test(NAME vitreo_find_mime_from_data_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_find_mime_from_data_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_find_mime_from_data_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 150)
endif()

# IWICStream factory, initialization and IStream behavior on Windows x86/x64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_wic_stream_probe.py")
    add_test(NAME vitreo_wic_stream_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_wic_stream_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_wic_stream_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 150)
endif()

# UCRT secure stdio sharing and error results on x86 and x64 Windows.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_crt_secure_stdio_probe.py")
    add_test(NAME vitreo_crt_secure_stdio_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_crt_secure_stdio_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_crt_secure_stdio_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 150)
endif()

# UCRT and MSVCRT descriptor offsets and exports, Windows x86 and x64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_crt_tell_probe.py")
    add_test(NAME vitreo_crt_tell_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_crt_tell_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_crt_tell_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 150)
endif()

# Cross-process Windows job identity and lifetime across PE32 and PE32+.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_named_job_probe.py")
    add_test(NAME vitreo_named_job_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_named_job_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_named_job_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 125)
    if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/job_accounting_probe.c")
        add_test(NAME vitreo_job_accounting_matches_windows
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_named_job_probe.py
                    $<TARGET_FILE:vitreo> job_accounting_probe)
        set_tests_properties(vitreo_job_accounting_matches_windows PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 125 RUN_SERIAL TRUE)
    endif()
    if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/job_accounting_period_probe.c")
        add_test(NAME vitreo_job_accounting_period_matches_windows
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_named_job_probe.py
                    $<TARGET_FILE:vitreo> job_accounting_period_probe)
        set_tests_properties(vitreo_job_accounting_period_matches_windows PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 125 RUN_SERIAL TRUE)
    endif()
    if(EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/job_implicit_membership_probe.c")
        add_test(NAME vitreo_job_implicit_membership_matches_windows
            COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_named_job_probe.py
                    $<TARGET_FILE:vitreo> job_implicit_membership_probe)
        set_tests_properties(vitreo_job_implicit_membership_matches_windows PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 240 RUN_SERIAL TRUE)
    endif()
endif()

# HWND-backed DXGI buffer dimensions for empty client rectangles on x86 and x64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_dxgi_empty_client_probe.py")
    add_test(NAME vitreo_dxgi_empty_client_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_dxgi_empty_client_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_dxgi_empty_client_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 160 RUN_SERIAL TRUE)
endif()

# Strong-signature chain policy, including Windows guest layouts and trust bits.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py"
   AND EXISTS "${CMAKE_SOURCE_DIR}/tools/oracle_probe/crypt_chain_strong_probe.c")
    add_test(NAME vitreo_crypt_chain_strong_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> crypt_chain_strong_probe --lib crypt32)
    set_tests_properties(vitreo_crypt_chain_strong_matches_windows PROPERTIES
        TIMEOUT 400 RUN_SERIAL TRUE)
endif()

# Strong-signature policy on CRL and OCSP, including reuse of cached answers.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_crypt_chain_strong_revocation_probe.py")
    add_test(NAME vitreo_crypt_chain_strong_revocation_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_crypt_chain_strong_revocation_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_crypt_chain_strong_revocation_matches_windows PROPERTIES
        TIMEOUT 400 RUN_SERIAL TRUE)
endif()

# Persistent software-KSP ECDSA keys and reopening across PE32 and PE32+.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_ncrypt_ecdsa_lifecycle_probe.py")
    add_test(NAME vitreo_ncrypt_ecdsa_lifecycle_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_ncrypt_ecdsa_lifecycle_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_ncrypt_ecdsa_lifecycle_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 160 RUN_SERIAL TRUE)
endif()

# Task dialogs with a callback-owned HWND, modal message delivery and timer.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_task_dialog_callback_probe.py")
    add_test(NAME vitreo_task_dialog_callback_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_task_dialog_callback_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_task_dialog_callback_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 75 RUN_SERIAL TRUE)
endif()

# Profile directory buffer sizing and user-token access.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_user_profile_directory_probe.py")
    add_test(NAME vitreo_user_profile_directory_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_user_profile_directory_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_user_profile_directory_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 65 RUN_SERIAL TRUE)
endif()

# Contended critical-section entry during ExitProcess DLL detach.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_exit_critical_section_probe.py")
    add_test(NAME vitreo_exit_critical_section_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_exit_critical_section_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_exit_critical_section_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 110)
endif()

# GetThreadIOPendingFlag and NtQueryInformationThread(ThreadIsIoPending) for
# pipes, sockets (with and without a completion port), directory watches,
# another process's thread and handle rights, compared with native Windows
# recordings (x64 and x86).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_thread_io_pending_probe.py")
    add_test(NAME vitreo_thread_io_pending_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_thread_io_pending_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_thread_io_pending_matches_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()

# x64 RtlVirtualUnwind: KNONVOLATILE_CONTEXT_POINTERS, establisher frame in
# prologs and epilogs, tail-call epilogs and chained unwind info, compared
# with a native Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_virtual_unwind_pointers_probe.py")
    add_test(NAME vitreo_virtual_unwind_pointers_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_virtual_unwind_pointers_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_virtual_unwind_pointers_match_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 90)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_loader_thread_serialization_probe.py")
    add_test(NAME vitreo_loader_thread_serialization_matches_windows
        COMMAND python3
            ${CMAKE_SOURCE_DIR}/tools/check_loader_thread_serialization_probe.py
            $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_loader_thread_serialization_matches_windows
        PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_popf_user_flags_probe.py")
    add_test(NAME vitreo_popf_user_flags_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_popf_user_flags_probe.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_popf_user_flags_matches_windows PROPERTIES
        TIMEOUT 120 SKIP_RETURN_CODE 77)
endif()

# vulkan-1.dll as the Khronos loader: guest layer DLLs (x64 and x86) built from
# tools/oracle_probe/vulkan_layer_probe*.c, discovered from manifests and run
# in the instance and device chains, compared with the Windows recording.
# Skips without mingw-w64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_vulkan_layer_probe.py")
    add_test(NAME vitreo_vulkan_layers_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_vulkan_layer_probe.py $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_vulkan_layers_match_windows PROPERTIES TIMEOUT 1200)
endif()

# avifil32 (AVIFile) read side: the probe builds its own AVI/WAVE files and
# walks every read export and COM method, x64 and x86, compared with the
# Windows recording. Skips without mingw-w64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_avifil32_probe.py")
    add_test(
        NAME vitreo_avifil32_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_avifil32_probe.py
                $<TARGET_FILE:vitreo>
    )
    set_tests_properties(vitreo_avifil32_matches_windows PROPERTIES TIMEOUT 1200)
endif()

# GetBinaryTypeW/A classify a file as an image section would (SCS_* or
# ERROR_BAD_EXE_FORMAT), compared with the Windows recording x64 and x86.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_get_binary_type_probe.py")
    add_test(
        NAME vitreo_get_binary_type_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_get_binary_type_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# NtQueryVirtualMemory classes 0 and 2 (MEMORY_BASIC_INFORMATION and the
# mapped-file name) with their length / handle / class statuses, x64 and x86,
# compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_nt_query_virtual_memory_probe.py")
    add_test(
        NAME vitreo_nt_query_virtual_memory_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_nt_query_virtual_memory_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# NtReadVirtualMemory / NtWriteVirtualMemory (statuses, byte counts, partial
# copies; x64 and x86) and the register state a raw x64 SYSCALL returns with,
# compared with the Windows recordings.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_native_service_probes.py")
    add_test(
        NAME vitreo_native_service_probes_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_native_service_probes.py
                $<TARGET_FILE:vitreo>
    )
endif()

# Scalar integer instructions against real hardware in every translation tier
# (default JIT, stencil JIT, interpreter): results, the flags the SDM defines,
# and the values an Intel processor gives the flags it leaves undefined.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_scalar_insn_flags.py")
    add_test(
        NAME vitreo_scalar_insn_flags_match_intel
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_scalar_insn_flags.py
                $<TARGET_FILE:vitreo>
    )
endif()

# NtCreateSection over NtOpenFile handles (SEC_IMAGE, SEC_IMAGE_NO_EXECUTE,
# SEC_COMMIT, access rights, refusal statuses) and NtMapViewOfSection image
# views, x64 and x86, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_nt_create_section_probe.py")
    add_test(
        NAME vitreo_nt_create_section_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_nt_create_section_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# The native services a self-protecting image calls before its own code runs
# (NtOpenSection, NtSetInformationProcess / Thread, the debug classes of
# NtQueryInformationProcess, NtCreateDebugObject, NtClose on handles that name
# nothing, NtRaiseHardError's argument checks), x64 and x86, compared with the
# Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_nt_debug_services_probe.py")
    add_test(
        NAME vitreo_nt_debug_services_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_nt_debug_services_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# Same-CPL far transfers and their stack widths, measured on Windows WoW64.
add_test(
    NAME vitreo_far_mode_matches_windows
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_far_mode_probe.py
            $<TARGET_FILE:vitreo>
)
set_tests_properties(vitreo_far_mode_matches_windows PROPERTIES
    SKIP_RETURN_CODE 77
    TIMEOUT 200
)

# EnumResourceTypesA / W / ExA / ExW: order, callback arguments, stopping,
# errors and the Ex flags, x64 and x86, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_enum_resource_types_probe.py")
    add_test(
        NAME vitreo_enum_resource_types_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_enum_resource_types_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# ntdll LdrFindResource_U / LdrFindResourceDirectory_U / LdrAccessResource:
# statuses, language choice, levels and module handles, x64 and x86.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_ldr_resource_probe.py")
    add_test(
        NAME vitreo_ldr_resource_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_ldr_resource_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# The EXCEPTION_RECORD and CONTEXT a 32-bit handler receives, and that they
# survive a handler that uses a lot of stack, compared with Windows.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_x86_exception_context_probe.py")
    add_test(
        NAME vitreo_x86_exception_context_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_x86_exception_context_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# A 32-bit frame handler that unwinds and continues without returning,
# then further exceptions in the same frame, compared with Windows.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_seh32_unwind_continue_probe.py")
    add_test(
        NAME vitreo_seh32_unwind_continue_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_seh32_unwind_continue_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# 32-bit system exports begin with position-independent, hot-patchable code.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_export_prologue_probe.py")
    add_test(
        NAME vitreo_export_prologue_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_export_prologue_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# CoCreateInstance(CLSID_DirectSound / CLSID_DirectSound8): the uninitialized
# playback object, its class factory and DSERR_UNINITIALIZED, x86 and x64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_dsound_cocreate_probe.py")
    add_test(
        NAME vitreo_dsound_cocreate_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_dsound_cocreate_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# GetNamedPipeServerProcessId / GetNamedPipeClientProcessId return Windows
# process ids from either end, x86 and x64.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_named_pipe_peer_id_probe.py")
    add_test(
        NAME vitreo_named_pipe_peer_ids_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_named_pipe_peer_id_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# SHGetPropertyStoreFromParsingName: name parsing, COM state, flag validity
# and interface results, x86 and x64. The stores themselves are a recorded gap.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_propstore_from_parsing_name_probe.py")
    add_test(
        NAME vitreo_propstore_from_parsing_name_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_propstore_from_parsing_name_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# Code that rewrites code it has already executed runs the new bytes.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_self_modifying_code_probe.py")
    add_test(
        NAME vitreo_self_modifying_code_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_self_modifying_code_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# The overflow flag after ROL/ROR with a count above one, per operand form,
# compared with a recording from Intel hardware.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_rotate_overflow_probe.py")
    add_test(
        NAME vitreo_rotate_overflow_matches_hardware
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_rotate_overflow_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# Every source of the processor count agrees, x64 and x86.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_processor_count_sources_probe.py")
    add_test(
        NAME vitreo_processor_count_sources_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_processor_count_sources_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# EFLAGS.TF single-step exceptions: where the trap lands, the record, the
# handler's context and re-arming, x64 and x86, compared with Windows.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_trap_flag_probe.py")
    add_test(
        NAME vitreo_trap_flag_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_trap_flag_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# NtQueryInformationThread(ThreadBasicInformation): size, ReturnLength, check
# order and every field, x64 and x86, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_thread_basic_info_probe.py")
    add_test(
        NAME vitreo_thread_basic_info_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_thread_basic_info_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# PEB->ProcessParameters environment: Environment, EnvironmentSize,
# EnvironmentVersion and Length, how GetEnvironmentVariableW /
# GetEnvironmentStringsW relate to the block, and what sets and deletes do to
# it, x64 and x86, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_process_parameters_environment_probe.py")
    add_test(
        NAME vitreo_process_parameters_environment_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_process_parameters_environment_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# CryptBinaryToStringA / CryptBinaryToStringW: the text of every format and
# new-line modifier, the size query, short buffers and the errors, x64 and
# x86, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_crypt_binary_to_string_probe.py")
    add_test(
        NAME vitreo_crypt_binary_to_string_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_crypt_binary_to_string_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# x86 vectored-handler non-local exit: the probe's VEH longjmps out of the
# handler at every deliberate fault (sec_reserve_views_probe, x64 and x86, -O0).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_sec_reserve_views_probe.py")
    add_test(
        NAME vitreo_sec_reserve_views_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_sec_reserve_views_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# GetXStateFeaturesMask legacy bits per ContextFlags group, Locate/Set/Get on
# trimmed records and CopyContext's control-bit / source-without-XState cases,
# x64 and x86 (the processor-independent companion of xstate_context_probe,
# whose full recording vitreo_xstate_context_tests replays).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py")
    add_test(
        NAME vitreo_xstate_context_groups_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> xstate_context_groups_probe
    )
endif()

# ntdll's heap (RtlCreateHeap / RtlDestroyHeap / RtlAllocateHeap / ...) and
# its sharing with kernel32's heap, x64 and x86, compared with the Windows
# recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_rtl_heap_probe.py")
    add_test(
        NAME vitreo_rtl_heap_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_rtl_heap_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# RtlFreeUnicodeString (frees Buffer from the process heap, zeroes the
# bitness-correct UNICODE_STRING, leaves it untouched for a NULL Buffer) and
# RtlGetLastNtStatus (TEB.LastStatusValue, stored by RtlNtStatusToDosError,
# not by its NoTeb variant or SetLastError), x64 and x86, compared with the
# Windows recording. Recorded gaps: kernel32 failure paths set the Win32
# error without storing the NT status (CreateFileW / CloseHandle /
# WaitForSingleObject); a new
# thread starts with LastStatusValue 0, Windows leaves a loader status there.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py")
    add_test(
        NAME vitreo_rtl_string_status_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> rtl_string_status_probe
                --gap "^((createfile_missing|closehandle_bogus|wait_bogus) .*) status=0x[0-9a-f]+$=>\\1"
                --gap "^(fresh_thread +).*=>\\1"
    )
endif()

# kernel32 exports Windows forwards to ntdll, called by both names, x64 and
# x86: Encode/DecodeSystemPointer (the KUSER_SHARED_DATA Cookie formula),
# InitOnceInitialize, RestoreLastError, RtlZeroMemory, RtlMoveMemory,
# InterlockedCompareExchange64 (x86) and RtlIsEcCode (x64).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py")
    add_test(
        NAME vitreo_k32_ntdll_forwarders_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> k32_ntdll_forwarder_probe
    )
endif()

# kernel32 -> ntdll forwarders with no (or a thin) Learn page, by both names:
# LogUnexpectedCodepath (x64 and x86), and on x64 __misaligned_access and
# __chkstk (no register changes; StackLimit covers the probe; a probe past
# the reservation is STATUS_STACK_OVERFLOW) and _local_unwind (an RtlUnwind
# to the target frame: handlers, flags, resume context).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py")
    add_test(
        NAME vitreo_k32_ntdll_misc_forwarders_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> k32_ntdll_misc_forwarder_probe
    )
endif()

# ResolveDelayLoadedAPI / ResolveDelayLoadsFromDll (and their ntdll Ldr
# names), x64 and x86: IAT and module-handle writes, the failure hooks and
# DELAYLOAD_INFO, and ResolveDelayLoadsFromDll on the probe's own
# delay-import directory (built with dlltool -y).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py")
    add_test(
        NAME vitreo_delayload_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> delayload_probe
                --delayimp "normaliz.dll=IdnToAscii@20,IdnToUnicode@20"
                --delayimp "version.dll=GetFileVersionInfoSizeA@8,AaaVitreoNoSuchExport@0"
                --delayimp "vitreo_missing_dl.dll=VitreoMissingDlExport@0"
    )
endif()

# Vectored continue handlers (Add/RemoveVectoredContinueHandler and their
# ntdll names), x64 and x86: run after a vectored handler, a frame-based
# handler or the top-level filter continues, in list order, CONTEXT edits
# applied, stopped by EXCEPTION_CONTINUE_EXECUTION; separate handle lists;
# NULL handlers accepted.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py")
    add_test(
        NAME vitreo_vectored_continue_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_oracle_line_probe.py
                $<TARGET_FILE:vitreo> vectored_continue_probe
    )
endif()

# ntdll's event services and their names in the Win32 BaseNamedObjects
# namespace, x64 and x86, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_nt_event_probe.py")
    add_test(
        NAME vitreo_nt_event_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_nt_event_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# Every kernel32 export Windows forwards to ntdll is also an ntdll export
# under its forwarder name, x64 and x86 (table from dumpbin /exports).
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_ntdll_forwarders.py")
    add_test(
        NAME vitreo_ntdll_forwarders_exported
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_ntdll_forwarders.py
                $<TARGET_FILE:vitreo>
    )
endif()

# The path GetModuleFileNameW reports for a built-in DLL is a protected file
# holding the module's image, compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_builtin_dll_file_probe.py")
    add_test(
        NAME vitreo_builtin_dll_files_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_builtin_dll_file_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# Winsock scatter sends and the ConnectEx socket context.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_winsock_buffer_probes.py")
    add_test(NAME vitreo_winsock_buffers_match_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_winsock_buffer_probes.py
                $<TARGET_FILE:vitreo>)
    set_tests_properties(vitreo_winsock_buffers_match_windows PROPERTIES
        SKIP_RETURN_CODE 77 TIMEOUT 130 RUN_SERIAL TRUE)
endif()

# The WSAEventSelect network event record (when FD_* events are recorded,
# re-enabled and reported), compared with the Windows recording.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/check_ws2_event_record_probe.py")
    add_test(
        NAME vitreo_ws2_event_record_matches_windows
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/check_ws2_event_record_probe.py
                $<TARGET_FILE:vitreo>
    )
endif()

# The baseline gate is a RATCHET: JIT coverage may rise freely, never fall.
# It exists because a lowering that stops being *reached* -- a dispatch chain
# edit, a stencil-gate removal -- passes every behavioural test in the suite,
# since the interpreter delegate returns identical answers. That is exactly how
# x87 sat at 0% on 64-bit blocks unnoticed.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/isa_audit.py")
    add_test(
        NAME vitreo_isa_coverage_ratchet
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/isa_audit.py
                --check-baseline ${CMAKE_SOURCE_DIR}/tools/isa_baseline.json
    )
endif()

# ------------------------------------------------------------------------------
# Instruction-FORM coverage gate (jit-refactor/, blueprint section 3)
# ------------------------------------------------------------------------------
#
# The two gates above are keyed on ICLASS MNEMONICS. An instruction counts as
# covered as soon as one of its encodings is, which is a real blind spot and
# not a theoretical one: it is why the JIT could execute VEX ADDPS through the
# legacy two-operand ADDPS lowering -- ignoring vvvv, never zeroing
# YMM[255:128] -- while the audit reported ADDPS covered, and why the x87
# fallback could lack FDIV m32real/m64real while reporting FDIV covered.
#
# This gate is keyed on architectural FORMS generated from Intel XED's ISA
# database (10,974 of them, against 1,270 Opcode enum entries), and fails when
# a CPUID-advertised feature gains a form Vitreo cannot decode. The 59 forms
# already in that state when the gate was introduced are enumerated with a
# reason each in generated/unsupported_allowlist.csv; deleting a line from
# that file is how a fix is claimed, and the gate can only get stricter.
#
# The catalog is committed, so this test needs no network and no XED checkout.
# Regenerate it deliberately:
#   jit-refactor/tools/generate_isa_catalog.py <xed>/datafiles \
#       jit-refactor/generated/OPCODE_FORMS.csv
# The generated opcode-identifier table is indexed positionally, so an enum
# entry added without regenerating it shifts every later name by one -- the
# table becomes confidently wrong rather than obviously broken. The
# Decoder.OpcodeNamesAreNotShifted unit test catches a shift at its anchors;
# this catches the table being stale at all.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/gen_opcode_names.py")
    add_test(
        NAME vitreo_opcode_names_current
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/gen_opcode_names.py --check
    )
endif()

# ADR-0006. A sequence duplicated across a 32-bit and a 64-bit file is how a
# fix reaches one guest and not the other: emit_set_lazy_flags64 held its own
# copy of the lazy-flag publication, so a two-store optimisation landed on
# 32-bit and silently missed x64 while every gate stayed green. This ratchets
# that count down and never lets it rise.
if(EXISTS "${CMAKE_SOURCE_DIR}/tools/jit_dup_scan.py")
    add_test(
        NAME vitreo_jit_duplication_ratchet
        COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/jit_dup_scan.py check
                ${CMAKE_SOURCE_DIR}/jit-refactor/generated/jit_duplication_baseline.json
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/jit-refactor/tools/isa_coverage.py")
    add_test(
        NAME vitreo_isa_form_coverage
        COMMAND python3 ${CMAKE_SOURCE_DIR}/jit-refactor/tools/isa_coverage.py
                --catalog ${CMAKE_SOURCE_DIR}/jit-refactor/generated/OPCODE_FORMS.csv
                --annotations ${CMAKE_SOURCE_DIR}/jit-refactor/annotations.csv
                --out ${CMAKE_BINARY_DIR}/OPCODE_COVERAGE.csv
                --allowlist
                  ${CMAKE_SOURCE_DIR}/jit-refactor/generated/unsupported_allowlist.csv
                --ratchet
                  ${CMAKE_SOURCE_DIR}/jit-refactor/generated/coverage_baseline.json
                --check --quiet
    )
endif()

# ------------------------------------------------------------------------------
# Level 1: pure units -- no runtime, no frameworks
# ------------------------------------------------------------------------------

vitreo_add_test(NAME vitreo_base_tests
    SOURCES
        test_result.cpp
        test_environment_flag.cpp
        service_registry_test.cpp
        base/test_diagnostics.cpp
        base/test_present_cpu.cpp
        base/test_switch_registry.cpp
        base/test_filetime.cpp
        base/test_case_fold.cpp
        base/test_rtl_upcase.cpp
        base/test_case_domains.cpp
    DEPS vitreo_core vitreo_base
)

set(VITREO_MEMORY_TEST_SOURCES
    memory/test_memory.cpp
    memory/test_range_bounds.cpp
    memory/test_linear_reservation.cpp
    memory/test_linear_jit_view.cpp
    memory/test_identity_mapping.cpp
    memory/test_write_watch.cpp
    memory/test_jit_code_page_scan.cpp
    memory/test_x64_high_arena.cpp
    memory/test_guest_volatile_metadata.cpp
)

# test_recoverable_fault.cpp exercises recovery from a fault taken inside
# JIT-generated code. Its stub is hand-assembled ARM64 machine words in a
# MAP_JIT page, so it is meaningless on x86_64 -- and worse than meaningless
# if merely made to compile: the binary builds and then dies with SIGILL on
# the first ARM64 instruction. Exclude it by architecture rather than
# #ifdef-ing the body, so the reason stays visible at the build level.
if(VITREO_ARCH_ARM64)
    list(APPEND VITREO_MEMORY_TEST_SOURCES memory/test_recoverable_fault.cpp)
endif()

# Native x86_64 backend: segment/TEB handling. These tests execute segment
# loads and read through GS, so they only exist on the Intel backend.
if(VITREO_ARCH_X86_64)
    vitreo_add_test(NAME vitreo_cpu_x64_tests
        SOURCES
            cpu/test_x64_segments.cpp
            cpu/test_segment_override_rewrite.cpp
            cpu/test_x64_guest_thread.cpp
            cpu/test_native64.cpp
            cpu/test_compat32.cpp
            cpu/test_x64_exception_bridge.cpp
            cpu/test_host_protection_snapshot.cpp
        DEPS
            vitreo_cpu_x64
            vitreo_memory
            vitreo_cpu_decode
            vitreo_cpu_interpreter
            vitreo_cpu_jit
    )
endif()

vitreo_add_test(NAME vitreo_sync_tests
    SOURCES
        core/sync/test_recursive_lock.cpp
        core/sync/test_striped_rwlock.cpp
        core/sync/test_timed_condition.cpp
        core/sync/test_wait_pace.cpp
        core/sync/test_wait_trace.cpp
    DEPS
        vitreo_base
)

vitreo_add_test(NAME vitreo_compression_tests
    SOURCES
        core/compression/test_cabinet_mszip.cpp
        core/compression/test_lzx.cpp
        core/compression/test_seven_zip.cpp
    DEPS vitreo_core vitreo_compression
)

vitreo_add_test(NAME vitreo_wmi_path_tests
    SOURCES winapi/ole32/test_wmi_path.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
    COMPILE_DEFINITIONS VITREO_ORACLE_PROBE_DIR="${PROJECT_SOURCE_DIR}/tests/oracle_data"
)

vitreo_add_test(NAME vitreo_nt_status_to_dos_tests
    SOURCES winapi/ntdll/test_nt_status_to_dos.cpp
    DEPS vitreo_winapi_base
    COMPILE_DEFINITIONS VITREO_ORACLE_PROBE_DIR="${PROJECT_SOURCE_DIR}/tests/oracle_data"
)

# The generated NTFS view of capsule volumes against the winoracle NTFS
# recordings (tools/oracle_probe/ntfs_volume_probe).
vitreo_add_test(NAME vitreo_ntfs_volume_tests
    SOURCES winapi/ntdll/test_ntfs_volume.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
    COMPILE_DEFINITIONS VITREO_ORACLE_PROBE_DIR="${PROJECT_SOURCE_DIR}/tests/oracle_data"
)

vitreo_add_test(NAME vitreo_mscms_tests
    SOURCES winapi/mscms/test_mscms.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
    COMPILE_DEFINITIONS VITREO_ORACLE_PROBE_DIR="${PROJECT_SOURCE_DIR}/tests/oracle_data"
)

# WinINet InternetCanonicalizeUrl / status callbacks / timeouts, ole32
# StgOpenStorageOnILockBytes / MkParseDisplayName and oleaut32 #114 #184
# #417 against tools/oracle_probe/wininet_canon_status_probe.c and
# ole_moniker_storage_date_probe.c recordings.
vitreo_add_test(NAME vitreo_mpc_contract_tests
    SOURCES
        winapi/wininet/test_wininet_canon_status.cpp
        winapi/ole32/test_storage_lockbytes_moniker.cpp
        winapi/oleaut32/test_oleaut32_date_frame.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
    COMPILE_DEFINITIONS VITREO_ORACLE_PROBE_DIR="${PROJECT_SOURCE_DIR}/tests/oracle_data"
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_mscms_contract.py")
    add_test(NAME audit_mscms_contract
        COMMAND python3 ${PROJECT_SOURCE_DIR}/tools/generate_mscms_contract.py --check)
endif()

# Focused real MSXML DOM/class-object activation contract, both guest ABIs.
vitreo_add_test(NAME vitreo_msxml_factory_tests
    SOURCES winapi/msxml/test_msxml_document2.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)

# VBScript engine + script host against cscript.exe recordings
# (tools/oracle_probe/vbscript, tests/oracle_data/vbscript).
vitreo_add_test(NAME vitreo_vbscript_tests
    SOURCES winapi/script/test_vbscript_conformance.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)

vitreo_add_test(NAME vitreo_activeds_tests
    SOURCES winapi/activeds/test_activeds.cpp
    DEPS vitreo_winapi_system vitreo_winapi_com vitreo_winapi_core vitreo_memory
)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_com_factory_contract.py")
    add_test(NAME audit_com_factory_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_com_factory_contract.py
            --check ${PROJECT_SOURCE_DIR}/src/winapi/com/ole32/com_factory_contract.inc)
endif()
# The NLS locale table regenerated from CLDR must equal the checked-in one
# (77 = the host ICU/CLDR version differs from the table's: not checkable here).
add_test(NAME audit_nls_locale_table
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/gen_nls_locales.py --check)
set_tests_properties(audit_nls_locale_table PROPERTIES SKIP_RETURN_CODE 77)
# WMI class schema generated from the Windows recording.
add_test(NAME audit_wmi_schema
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/gen_wmi_schema.py --check)
# Restart Manager over the process model, both guest ABIs, against
# tools/oracle_probe/rstrtmgr_probe{32,64}.expected.
vitreo_add_test(NAME vitreo_rstrtmgr_tests
    SOURCES winapi/rstrtmgr/test_rstrtmgr.cpp
    DEPS vitreo_winapi_system vitreo_winapi_com vitreo_winapi_core vitreo_memory
    COMPILE_DEFINITIONS VITREO_RM_PROBE_DIR="${PROJECT_SOURCE_DIR}/tests/oracle_data"
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_rstrtmgr_contract.py")
    add_test(NAME audit_rstrtmgr_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_rstrtmgr_contract.py --check)
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_activeds_contract.py")
    add_test(NAME audit_activeds_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_activeds_contract.py --check)
endif()

# Original normalized HID report ABI, audited against the Windows SDK oracle.
vitreo_add_test(NAME vitreo_gamepad_hid_report_tests
    SOURCES winapi/hid/test_gamepad_hid_report.cpp
    DEPS vitreo_core
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_hid_io_statuses.py")
    add_test(NAME audit_hid_io_statuses
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_hid_io_statuses.py --check)
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_io_event_contract.py")
    add_test(NAME audit_io_event_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_io_event_contract.py --check)
endif()
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_hid_sdk_layout.py")
    add_test(NAME audit_hid_sdk_layout
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_hid_sdk_layout.py --check)
endif()

vitreo_add_test(NAME vitreo_gamepad_hid_raw_input_tests
    SOURCES winapi/hid/test_gamepad_hid_raw_input.cpp
    DEPS vitreo_winapi vitreo_memory vitreo_pe_loader vitreo_cpu_jit
        vitreo_execution_runtime
)

vitreo_add_test(NAME vitreo_gamepad_hid_parser_tests
    SOURCES winapi/hid/test_gamepad_hid_parser.cpp
    DEPS vitreo_winapi_system vitreo_memory vitreo_pe_loader vitreo_cpu_jit
        vitreo_execution_runtime
)

vitreo_add_test(NAME vitreo_gamepad_xinput_tests
    SOURCES winapi/xinput/test_xinput.cpp
    DEPS vitreo_winapi_media vitreo_memory
)

# Exercise the real media decoder with a controlled slow host audio device.
# Linking only this backend prevents the device substitute affecting WinAPI
# or CoreAudio tests and keeps the timing regression independent of hardware.
vitreo_add_test(NAME vitreo_media_startup_tests
    SOURCES
        audio/test_media_startup.cpp
        ${CMAKE_SOURCE_DIR}/src/audio/ffmpeg/ffmpeg_media_player.cpp
    DEPS vitreo_core
)

vitreo_add_test(NAME vitreo_coreaudio_voice_tests
    SOURCES
        audio/test_coreaudio_voice.cpp
    DEPS vitreo_audio
)

vitreo_add_test(NAME vitreo_coreaudio_capture_tests
    SOURCES
        audio/test_coreaudio_capture_devices.cpp
    DEPS vitreo_audio
)

vitreo_add_test(NAME vitreo_memory_tests
    SOURCES ${VITREO_MEMORY_TEST_SOURCES}
    DEPS vitreo_memory
)

vitreo_add_test(NAME vitreo_checkpoint_tests
    SOURCES
        runtime/test_checkpoint.cpp
    DEPS
        vitreo_checkpoint
        vitreo_memory
        vitreo_cpu_state
)

vitreo_add_test(NAME vitreo_capsule_tests
    SOURCES
        capsule/test_vfs.cpp
        capsule/test_iso_filesystem.cpp
        capsule/test_cd_image.cpp
        capsule/test_image_mount_store.cpp
        capsule/test_paths.cpp
        capsule/vfs/test_directory.cpp
        capsule/vfs/test_file_stream.cpp
        capsule/env/test_env_store.cpp
        capsule/registry/test_registry.cpp
    DEPS vitreo_capsule_vfs vitreo_capsule_env vitreo_capsule_registry
)

# ------------------------------------------------------------------------------
# CPU: decode, interpreter, JIT, SEH
# ------------------------------------------------------------------------------

# Explicitly built measurement tool, kept out of normal test builds/runs.
add_executable(vitreo_decode_cold_bench EXCLUDE_FROM_ALL
    cpu/bench_block_decoder.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/execution/block_decoder.cpp)
target_include_directories(vitreo_decode_cold_bench PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(vitreo_decode_cold_bench PRIVATE
    vitreo_cpu_jit vitreo_cpu_decode vitreo_memory)

add_executable(vitreo_jit_cold_compile_bench EXCLUDE_FROM_ALL
    cpu/bench_jit_cold_compile.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/execution/block_decoder.cpp)
target_include_directories(vitreo_jit_cold_compile_bench PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(vitreo_jit_cold_compile_bench PRIVATE
    vitreo_cpu_jit vitreo_cpu_decode vitreo_memory)

add_executable(vitreo_jit_concurrent_compile_bench EXCLUDE_FROM_ALL
    cpu/bench_jit_concurrent_compile.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/execution/block_decoder.cpp)
target_include_directories(vitreo_jit_concurrent_compile_bench PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(vitreo_jit_concurrent_compile_bench PRIVATE
    vitreo_cpu_jit vitreo_cpu_decode vitreo_cpu_interpreter vitreo_memory)

add_executable(vitreo_jit_rep_scan_bench EXCLUDE_FROM_ALL
    cpu/bench_jit_rep_scan.cpp)
target_include_directories(vitreo_jit_rep_scan_bench PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(vitreo_jit_rep_scan_bench PRIVATE
    vitreo_cpu_jit vitreo_cpu_decode vitreo_cpu_interpreter vitreo_memory)

add_executable(vitreo_jit_memory_check_bench EXCLUDE_FROM_ALL
    cpu/bench_jit_memory_checks.cpp)
target_include_directories(vitreo_jit_memory_check_bench PRIVATE
    ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(vitreo_jit_memory_check_bench PRIVATE
    vitreo_cpu_jit vitreo_cpu_decode vitreo_cpu_interpreter vitreo_memory)

# An executable inside the capsule keeps its own Windows path even when the
# host names it through a symlink.
vitreo_add_test(NAME vitreo_known_exe_path_tests
    SOURCES app/test_known_windows_exe_path.cpp
    DEPS vitreo_cli vitreo_memory
    FRAMEWORKS CoreFoundation CFNetwork Security
)

# Shared main/callback dispatch fallback after a coalesced compile wait.
vitreo_add_test(NAME vitreo_jit_compile_dispatch_tests
    SOURCES cpu/test_jit_compile_dispatch.cpp
    DEPS vitreo_cli vitreo_cpu_jit vitreo_memory
    FRAMEWORKS CoreFoundation CFNetwork Security
)

vitreo_add_test(NAME vitreo_cpu_tests
    SOURCES
        winapi/test_guest_crt_accel.cpp
        winapi/test_guest_accel_x64.cpp
        flag_state_test.cpp
        exception_state_test.cpp
        cpu/test_state.cpp
        cpu/test_decoder.cpp
        cpu/test_instruction_length.cpp
        cpu/test_vex_alias_routing.cpp
        cpu/test_interpreter.cpp
        cpu/test_arithmetic.cpp
        cpu/test_zero_extension.cpp
        cpu/test_mov.cpp
        cpu/test_stack.cpp
        cpu/test_logical.cpp
        cpu/test_control.cpp
        cpu/test_cmp.cpp
        cpu/test_lea.cpp
        cpu/test_jumps.cpp
        cpu/test_shifts.cpp
        cpu/test_mul_div.cpp
        cpu/test_inc_dec_adc.cpp
        cpu/test_rotates.cpp
        cpu/test_atomics_misc.cpp
        cpu/test_bit_ops.cpp
        cpu/test_cmov_setcc.cpp
        cpu/test_string_ops.cpp
        cpu/test_jit_rep_scan.cpp
        cpu/test_indirect_ctrl.cpp
        cpu/test_sse_arith.cpp
        cpu/test_sse_data.cpp
        cpu/test_sse_conv.cpp
        cpu/test_sse_cmp.cpp
        cpu/test_sse_int.cpp
        cpu/test_sse_shuffle.cpp
        cpu/test_fpu.cpp
        cpu/test_mmx.cpp
        cpu/test_crypto_ops.cpp
        cpu/test_sse4.cpp
        cpu/test_vptest_contract.cpp
        cpu/test_legacy_usermode_isa.cpp
        cpu/test_avx_bmi.cpp
        cpu/test_avx_permute_gather.cpp
        cpu/test_avx256_widening.cpp
        cpu/test_adx_lazy_flags.cpp
        cpu/test_flag_overlay_direct_writers.cpp
        cpu/test_descriptor_table_stores.cpp
        cpu/test_maskmov_fault_suppression.cpp
        cpu/test_popcnt.cpp
        cpu/test_cpuid_extended.cpp
        cpu/test_cpuid_host_identity.cpp
        cpu/test_seh32.cpp
        cpu/test_context64_record.cpp
        cpu/test_block_cache.cpp
        cpu/test_block_cache_reentry.cpp
        cpu/test_packed_nodes.cpp
        cpu/test_block_decoder.cpp
        cpu/test_execute_only_fetch.cpp
        cpu/test_jit_codegen_dump.cpp
        cpu/test_decode_memo.cpp
        cpu/test_ir_release.cpp
        ${CMAKE_SOURCE_DIR}/src/runtime/execution/block_decoder.cpp
        cpu/test_jit_clobber_contract.cpp
        cpu/test_jit_execution.cpp
        cpu/test_jit_x87_native.cpp
        cpu/test_jit_esp_frame.cpp
        cpu/test_jit_short_rep.cpp
        cpu/test_jit_fault_precision.cpp
        cpu/test_jit_internal_jcc.cpp
        cpu/test_jit_compile_memo.cpp
        cpu/test_jit_arena_front_game.cpp
        cpu/test_parted_map.cpp
        cpu/test_jit_translation_store.cpp
        cpu/test_jit_translation_image.cpp
        cpu/test_jit_comba_throughput.cpp
        cpu/test_jit_fused_jcc_cmov.cpp
        cpu/test_jit_link_tail.cpp
        cpu/test_jit_link_patch.cpp
        cpu/test_jit_link_call_ret.cpp
        cpu/test_jit_link_chkstk.cpp
        cpu/test_jit_sticky_link.cpp
        cpu/test_jit_jcc_first_linked.cpp
        cpu/test_jit_jcc_first_lazy.cpp
        cpu/test_jit_native_alu_forms.cpp
        cpu/test_jit_popcnt_cmpxchg16b.cpp
        cpu/test_jit_sse_flag_terminators.cpp
        cpu/test_jit_hop_budget.cpp
        cpu/test_jit_jcc_retarget.cpp
        cpu/test_jit_cold_residency.cpp
        cpu/test_jit_ir_tier.cpp
        cpu/test_jit_sse_forwarding.cpp
        cpu/test_jit_native_callret.cpp
        cpu/test_jit_shadow_ret.cpp
        cpu/test_jit_x64_call_ret.cpp
        cpu/test_jit_ret_ic.cpp
        cpu/test_jit_lowering_shape.cpp
        cpu/test_jit_mode64_pinned_add.cpp
        cpu/test_jit_mode64_pinned_sub.cpp
        cpu/test_jit_mode64_pinned_reg_alu.cpp
        cpu/test_jit_mode64_pinned_stack.cpp
        cpu/test_jit_shared_link_probe.cpp
        cpu/test_jit_jcc_first64.cpp
        cpu/test_jit_host_fp_env.cpp
        cpu/test_jit_store_ring.cpp
        cpu/test_jit_arm64_field_encoding.cpp
        cpu/test_jit_branch_reach_decline.cpp
        cpu/test_jit_shared_table.cpp
        cpu/test_jit_memo_lock.cpp
        cpu/test_jit_memory_footprint.cpp
        cpu/test_jit_inline_store.cpp
        cpu/test_jit_x64_inline_mem.cpp
        cpu/test_jit_mem_oolining.cpp
        cpu/test_jit_linear.cpp
        cpu/test_jit_linear64_dispatch.cpp
        cpu/test_jit_call_cont_inline.cpp
        cpu/test_jit_linear64_entry_proof.cpp
        cpu/test_jit_linear64_guard_shape.cpp
        cpu/test_jit_linear64_vector_operand.cpp
        cpu/test_jit_stack_window.cpp
        cpu/test_jit_field_access.cpp
        cpu/test_jit_vector_store_order.cpp
        cpu/test_jit_linear64_tso_crossing.cpp
        cpu/test_jit_abandoned_compile.cpp
        cpu/test_jit_linear64_semantics.cpp
        cpu/test_jit_linear64_high_address.cpp
        cpu/test_jit_linear64_extension.cpp
        cpu/test_guarded_copy.cpp
        cpu/test_jit_linear64_policy.cpp
        cpu/test_jit_linear64_load_faults.cpp
        cpu/test_jit_linear64_reservation_edges.cpp
        cpu/test_jit_linear64_store_guards.cpp
        cpu/test_jit_linear64_mixed_page.cpp
        cpu/test_jit_linear64_shared_helpers.cpp
        cpu/test_jit_linear64_random_sse.cpp
        cpu/test_jit_linear_access.cpp
        cpu/test_jit_linear_arena_reclaim.cpp
        cpu/test_jit_linear_arena_safepoint.cpp
        cpu/test_jit_linear_arena_epoch.cpp
        cpu/test_jit_linear_smc.cpp
        cpu/test_jit_smc_precise.cpp
        cpu/test_jit_linear64_check_byte.cpp
        cpu/test_jit_linear64_high_region.cpp
        cpu/test_jit_linear64_lock_rmw.cpp
        cpu/test_jit_linear_tso.cpp
        cpu/test_jit_linear64_replay.cpp
        cpu/test_jit_linear_view.cpp
        cpu/test_jit_linear32_view.cpp
        cpu/test_jit_linear32_calls.cpp
        cpu/test_jit_linear_store_checkbyte.cpp
        cpu/test_jit_mmx64.cpp
        cpu/test_jit_crc32.cpp
        cpu/test_jit_sse2_native.cpp
        cpu/test_jit_sha256_native.cpp
        cpu/test_jit_aes_native.cpp
        cpu/test_jit_sha1_native.cpp
        cpu/test_jit_pclmul_native.cpp
        cpu/test_simd_read_fault_contract.cpp
        cpu/test_vex_aligned_move_contract.cpp
        cpu/test_cmpxchg_fault_contract.cpp
        cpu/test_vex256_lane_split_decline.cpp
        cpu/test_xstate_fault_contract.cpp
        cpu/test_jit_sse_histogram.cpp
        cpu/test_jit_coverage.cpp
        cpu/test_virtual_tsc.cpp
        cpu/test_jit_provenance.cpp
        cpu/test_perf_window_helper_mem.cpp
        cpu/test_flag_liveness.cpp
        cpu/test_jit_ir.cpp
        cpu/test_ir_frontend.cpp
        cpu/test_ir_seam_a.cpp
        cpu/test_ir_emit.cpp
        cpu/test_ir_emit_linear.cpp
        cpu/test_ir_emit_store_protection.cpp
        cpu/test_ir_emit_sse.cpp
        cpu/test_ir_emit_narrow.cpp
        cpu/test_ir_emit_segment.cpp
        cpu/test_ir_emit_shift.cpp
        cpu/test_ir_emit_tier0_narrow.cpp
        cpu/test_ir_emit_branch.cpp
        cpu/test_ir_emit_call_stack.cpp
        cpu/test_ir_emit_folded_memory_operands.cpp
        cpu/test_ir_emit_inc_dec.cpp
        cpu/test_ir_emit_leave_ret.cpp
        cpu/test_ir_emit_regalloc_fusion.cpp
        cpu/test_ir_emit_scalar_reuse.cpp
        cpu/test_ir_emit_snapshot_backing.cpp
        cpu/test_ir_x64_memory.cpp
        cpu/test_jit_cfg_dispatch.cpp
        cpu/test_hot_block_census.cpp
        cpu/test_ir_x64_flag_recovery.cpp
        cpu/test_ir_x64_self_loop.cpp
        cpu/test_ir_x64_carry_chain.cpp
        cpu/test_ir_x64_alu_memory.cpp
        cpu/test_ir_x64_widen.cpp
        cpu/test_ir_nop.cpp
        cpu/test_ir_pe_block_differential.cpp
        cpu/test_ir_x64_narrow_mov.cpp
        cpu/test_ir_x64_narrow_alu_1_integer.cpp
        cpu/test_ir_x64_narrow_alu_2_sse_register.cpp
        cpu/test_ir_x64_narrow_alu_3_sse_memory.cpp
        cpu/test_ir_x64_sse_sd.cpp
        cpu/test_ir_x64_sse_fp.cpp
        cpu/test_ir_x64_sse_move.cpp
        cpu/test_ir_x64_sse_blocks.cpp
        cpu/test_ir_x64_fma.cpp
        cpu/test_ir_x64_narrow_alu_4_stack.cpp
        cpu/test_ir_x64_narrow_alu_5_lea_xchg_muldiv.cpp
        cpu/test_ir_x64_narrow_alu_6_shifts_conditions.cpp
        cpu/test_ir_x64_fused_branch.cpp
        cpu/test_ir_x64_side_exit.cpp
        cpu/test_ir_x64_joins.cpp
        cpu/test_ir_x64_bits_atomics.cpp
        cpu/test_ir_x64_sse_density.cpp
        cpu/test_ir_x64_addressing.cpp
        cpu/test_ir_spill_frame.cpp
        cpu/test_ir_passes.cpp
        cpu/test_jit_split_layout.cpp
        cpu/test_materialize_fast_path.cpp
        cpu/test_df_preserves_lazy_flags.cpp
        cpu/test_jit_parity.cpp
        cpu/test_jit_parity_arith.cpp
        cpu/test_jit_parity_carry.cpp
        cpu/test_jit_parity_comis_lahf.cpp
        cpu/test_jit_parity_control_flow.cpp
        cpu/test_jit_parity_crypto.cpp
        cpu/test_jit_parity_lea_mul_div.cpp
        cpu/test_jit_parity_lock.cpp
        cpu/test_jit_parity_mov.cpp
        cpu/test_jit_parity_native_alu.cpp
        cpu/test_jit_parity_rotates.cpp
        cpu/test_jit_rotate_flag_fuzz.cpp
        cpu/test_jit_flag_fuzz.cpp
        cpu/test_jit_trace_flags.cpp
        cpu/test_jit_mixed_tier.cpp
        cpu/test_jit_rotate_store_fault.cpp
        cpu/test_rotate_flags_oracle.cpp
        cpu/test_jit_shift_store_fault.cpp
        cpu/test_jit_xmm_dse.cpp
        cpu/test_jit_native_cvtsi2sd.cpp
        cpu/test_jit_parity_sequences.cpp
        cpu/test_jit_parity_shifts.cpp
        cpu/test_jit_parity_sse.cpp
        cpu/test_jit_parity_sse_convert.cpp
        cpu/test_jit_parity_sse_fp_arith.cpp
        cpu/test_jit_parity_sse_movdqu.cpp
        cpu/test_jit_parity_stack.cpp
        cpu/test_jit_parity_string_ops.cpp
        cpu/test_jit_parity_vex.cpp
        cpu/test_jit_parity_x87.cpp
        cpu/test_jit_parity_x87_memory_forms.cpp
        cpu/test_jit_parity_x87_results.cpp
        cpu/test_jit_sse_fp_parity.cpp
        cpu/test_jit_parity_64.cpp
        cpu/test_jit_parity_64_01_guarded_ud2.cpp
        cpu/test_jit_parity_64_02_alu_basic.cpp
        cpu/test_jit_parity_64_03_narrow_mem_movsx.cpp
        cpu/test_jit_parity_64_04_stack_control.cpp
        cpu/test_jit_parity_64_05_muldiv.cpp
        cpu/test_jit_parity_64_06_sse.cpp
        cpu/test_jit_parity_64_07_cmov_shift_rotate.cpp
        cpu/test_jit_parity_64_isa_corners.cpp
        cpu/test_jit_parity_64_08_shift32.cpp
        cpu/test_jit_parity_64_09_sse_moves.cpp
        cpu/test_jit_parity_64_10_cmov32_rotate.cpp
        cpu/test_jit_parity_64_11_jcc_fusion.cpp
        cpu/test_jit_parity_64_12_shift_jcc_fusion.cpp
        cpu/test_jit_parity_64_13_inline_memory.cpp
        cpu/test_jit_parity_64_14_shld_bt.cpp
        cpu/test_jit_parity_64_15_string_simd_mem.cpp
        cpu/test_jit_parity_64_16_xchg_lock.cpp
        cpu/test_jit_parity_64_17_vector_misc.cpp
        cpu/test_jit_parity_64_18_adx_wide_mul.cpp
        cpu/test_jit_parity_64_19_narrow_long_mode.cpp
        cpu/test_jit_parity_64_20_helper_marshal_x87.cpp
        cpu/test_jit_parity_64_21_long_mode_width.cpp
        cpu/test_jit_parity_64_22_cvt_broadcast.cpp
        cpu/test_jit_parity_64_23_store_jcc_fusion.cpp
        cpu/test_jit_parity_64_24_vex256_lane_split.cpp
        cpu/test_jit_parity_64_25_vex256_fma_integer.cpp
        cpu/test_jit_parity_64_26_mem_operand_simd.cpp
        cpu/test_jit_parity_64_27_rep_string.cpp
        cpu/test_jit_parity_64_28_sse_alignment.cpp
        cpu/test_jit_parity_64_29_delegation_sweep.cpp
        cpu/test_jit_parity_64_30_round_lane_tranche.cpp
        cpu/test_jit_parity_64_31_flag_codegen.cpp
        cpu/test_jit_parity_64_32_flag_sweep.cpp
        cpu/test_jit_parity_64_33_sse_fallback_forms.cpp
        cpu/test_jit_parity_64_34_partial_writer_liveness.cpp
        cpu/test_jit_parity_64_35_avx_hot_forms.cpp
        cpu/test_jit_parity_64_36_shuffle_sequences.cpp
        cpu/test_jit_parity_64_37_partial_xmm_writes.cpp
        cpu/test_jit_lock_prefix.cpp
        cpu/test_jit_idiom_fusion.cpp
        cpu/test_jit_crt_shift_inline.cpp
        cpu/test_jit_terminator_size.cpp
        cpu/test_jit_emission_golden.cpp
        cpu/test_sse_nan_invalid.cpp
        cpu/test_host_fp_environment_scope.cpp
        cpu/test_hardware_differential.cpp
        cpu/test_x64_corpus.cpp
        cpu/test_x64_fault_records.cpp
        cpu/test_string_repeat_prefix.cpp
        cpu/test_advertised_isa_executes.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
        vitreo_winapi_core
)

# The emission golden baseline is reviewed input that lives beside its test,
# not a build artifact, so the test needs to be told where its own source is.
target_compile_definitions(vitreo_cpu_tests PRIVATE
    VITREO_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/cpu"
    # The translation store's key generator (src/CMakeLists.txt,
    # cmake/JitSourceIdentity.cmake): the store test runs it on scratch
    # sources to prove a codegen-affecting change always changes the key.
    VITREO_TEST_CMAKE_COMMAND="${CMAKE_COMMAND}"
    VITREO_TEST_JIT_IDENTITY_SCRIPT="${CMAKE_SOURCE_DIR}/cmake/JitSourceIdentity.cmake"
    VITREO_TEST_JIT_IDENTITY_SOURCES="${CMAKE_BINARY_DIR}/generated/jit_identity/sources.txt")

# The opt-in ESP-frame form ([esp+disp] through X15) is parsed once per
# process (esp_frame_enabled's static) and belongs to Tier 0, which linear
# 32-bit blocks only reach with Tier 1 off, so its displacement-range test
# needs its own process with both knobs set; in the default suite it skips.
add_test(NAME vitreo_cpu_tests_esp_frame_on
    COMMAND vitreo_cpu_tests
        --gtest_filter=JitLinearTest.OrderedEspFrameAccessesReachPastTwelveBitDisplacements)
set_tests_properties(vitreo_cpu_tests_esp_frame_on PROPERTIES
    ENVIRONMENT "VITREO_JIT_ESP_FRAME=1;VITREO_JIT_IR=0")

# Native CALL/RET needs CALL rel links, whose mask is parsed once per process,
# so the protocol (host-stack frames and the VITREO_JIT_SHADOW_RET ring) runs
# in its own process; in the default suite those tests skip.
add_test(NAME vitreo_cpu_tests_native_callret_linked
    COMMAND vitreo_cpu_tests
        --gtest_filter=*NativeCall*:*NativeRet*:*ShadowRet*:*ShadowCallInd*)
set_tests_properties(vitreo_cpu_tests_native_callret_linked PROPERTIES
    ENVIRONMENT "VITREO_JIT_LINK_EDGES=31")

# The short-REP threshold knob is the immediate of one CMP. 4096 once parsed
# as valid and encoded CMP #0; past the 12-bit field it is now clamped to 4095
# (one log line), never masked or silently dropped. Parsed once per process,
# hence its own run.
add_test(NAME vitreo_cpu_tests_short_rep_knob_overflow
    COMMAND vitreo_cpu_tests
        --gtest_filter=JitExecTest.ShortRepKnobPastTheCmpFieldClampsTo4095:JitExecTest.ShortRepMovsb*:JitExecTest.ShortRepStosdMatchesInterpreter:JitExecTest.LongRepMovsbUsesHelperAndMatchesInterpreter:JitParity64Test.NativeRepMovsMatchesInterpreterAtEveryWidthAndDirection:JitParity64Test.NativeRepStosMatchesInterpreterAtEveryWidthAndDirection)
set_tests_properties(vitreo_cpu_tests_short_rep_knob_overflow PROPERTIES
    ENVIRONMENT "VITREO_JIT_SHORT_REP=4096")

# These require a fresh process: register pinning is chosen at startup.
# Both tests crashed before the pinless helper/recovery fixes.
add_test(NAME vitreo_jit_pinless_regressions
    COMMAND vitreo_cpu_tests
        --gtest_filter=JitLinear64Test.PublishesHelpersCreatedAfterFirstExecution:JitExecTest.InternalForwardJccUsesShr16ResultFlags:IrEmitFaultRecovery.PinlessBuildRetainsFaultObservableRecords)
set_tests_properties(vitreo_jit_pinless_regressions PROPERTIES
    ENVIRONMENT "VITREO_JIT_NO_PIN=1;VITREO_JIT_IR=32")

# ------------------------------------------------------------------------------
# CPU: hardware differential oracle
# ------------------------------------------------------------------------------
#
# Every other divergence test compares Vitreo to Vitreo, which cannot catch an
# interpreter that was wrong to begin with. This builds the same instruction
# executor for x86_64; the host x86 runner runs it, so `test_hardware_differential.cpp`
# can compare against a real x86 core rather than against our reading of the
# SDM.
#
# The oracle has no Vitreo dependencies on purpose: it is compiled for a
# different architecture than everything around it, so it cannot link the
# runtime.
if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64")
    add_executable(vitreo_x86_oracle
        ${CMAKE_CURRENT_SOURCE_DIR}/cpu/hardware_oracle/x86_reference.cpp)
    target_include_directories(vitreo_x86_oracle PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/cpu/hardware_oracle)
    set_target_properties(vitreo_x86_oracle PROPERTIES
        OSX_ARCHITECTURES "x86_64"
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    # This file assembles x86 machine code by hand; the C-style casts are the
    # readable form for that and are deliberate, as they are for gtest above.
    target_compile_options(vitreo_x86_oracle PRIVATE -Wno-old-style-cast)
    add_dependencies(vitreo_cpu_tests vitreo_x86_oracle)
    # Passed as a definition rather than a ctest environment entry because the
    # suite uses gtest discovery, so there is no single ctest test to attach an
    # environment to. VITREO_X86_ORACLE overrides it at run time; the test
    # skips itself if neither resolves, so a machine without the host x86 runner still runs
    # the rest of the suite.
    target_compile_definitions(vitreo_cpu_tests PRIVATE
        VITREO_X86_ORACLE_PATH="${CMAKE_CURRENT_BINARY_DIR}/vitreo_x86_oracle")
endif()

# ------------------------------------------------------------------------------
# CPU: Tier 1 IR gate A/B
# ------------------------------------------------------------------------------
#
# The same parity binary, re-run with the Tier 1 gate ON. Both arms assert
# against the interpreter, so a Tier 1 block that diverges fails here even
# though the default-off arm stays green.
#
# This has to be a separate ctest entry rather than a test inside the binary:
# `JitCompiler::ir_policy()` caches its parse in a `static const` ON PURPOSE --
# a gate that could change mid-process would let an IR-compiled block link to a
# stencil block emitted under a different pin ABI. So the only way to exercise
# the enabled arm is a fresh process with a different environment.
#
# `=all` rather than `=32` deliberately: it exercises admitted x64 forms and
# the decline path for unsupported forms. IrEmit64 asserts IR admission so
# an interpreter or baseline fallback cannot masquerade as x64 IR coverage.
# The filter is INTERPRETER-ORACLE tests plus the Tier 1 emission suite.
# `JitExecTest.*` is deliberately excluded: much of it asserts Tier 0's emitted
# SHAPE (`code_contains_word(adds_w(23,23,25))`, `nzcv_kind != 0`). The IR
# backend can choose different registers and flag representations for the same
# semantics. This gate checks execution through interpreter-oracle tests;
# baseline emission-shape tests remain in the default suite.
add_test(
    NAME vitreo_cpu_tests_ir_gate_on
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitParityTest.*:JitParity64Test.*:IrEmit*:IrX64Sse*:IrFrontend.*:IrSeamA.*:IrPasses.*:JitIr.*:SseSemantics.*:*IrX64FlagRecovery.*:JitExecTest.MidBlockJccKeepsItsSlotBesideATerminalSlot
)
set_tests_properties(vitreo_cpu_tests_ir_gate_on PROPERTIES
    ENVIRONMENT "VITREO_JIT_IR=all"
)

# The 32-bit linear suites through the guest's JIT view, as 32-bit programs run.
add_test(
    NAME vitreo_cpu_tests_linear32_view
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitLinearTest.*:JitLinearStoreCheckByteTest.*
)
set_tests_properties(vitreo_cpu_tests_linear32_view PROPERTIES
    ENVIRONMENT "VITREO_TEST_LINEAR32_VIEW=1"
)

# ------------------------------------------------------------------------------
# CPU: the linear64 model and the JIT view (dense translator Phase A)
# ------------------------------------------------------------------------------
#
# JitParity64Test normally runs on the scattered model. These reruns put the
# same interpreter-oracle tests on the hardware-protected linear reservation,
# then on the JIT view, where x64 accesses are direct (direct_access.hpp), in
# both tiers. JitLinear64Test is not rerun: its emission-shape tests assert
# the checked forms.
add_test(
    NAME vitreo_cpu_tests_parity_linear64
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitParity64Test.*
)
set_tests_properties(vitreo_cpu_tests_parity_linear64 PROPERTIES
    ENVIRONMENT "VITREO_TEST_PARITY_LINEAR64=1;VITREO_JIT_LINEAR64=1"
)
add_test(
    NAME vitreo_cpu_tests_jit_view_on
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitParity64Test.*:JitLinearViewTest.*
)
set_tests_properties(vitreo_cpu_tests_jit_view_on PROPERTIES
    ENVIRONMENT "VITREO_TEST_PARITY_LINEAR64=1;VITREO_JIT_LINEAR64=1;VITREO_JIT_VIEW=1"
)
add_test(
    NAME vitreo_cpu_tests_jit_view_on_ir
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitParity64Test.*:JitLinearViewTest.*
)
set_tests_properties(vitreo_cpu_tests_jit_view_on_ir PROPERTIES
    ENVIRONMENT "VITREO_TEST_PARITY_LINEAR64=1;VITREO_JIT_LINEAR64=1;VITREO_JIT_VIEW=1;VITREO_JIT_IR=all"
)

# A fresh process disables the optional pinned-read reuse pass while retaining
# the established flag passes. Compare behaviour without asserting reuse.
add_test(
    NAME vitreo_cpu_tests_ir_read_reuse_off
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitParityTest.*:JitParity64Test.*:IrEmit*-IrEmit.CrossInstructionPinnedReadReuse
)
set_tests_properties(vitreo_cpu_tests_ir_read_reuse_off PROPERTIES
    ENVIRONMENT "VITREO_JIT_IR=all;VITREO_JIT_IR_PASSES=7"
)

# Disable only scalar constant commoning, retaining pinned-value reuse and
# flag passes, to exercise the original instruction-local value shapes.
add_test(
    NAME vitreo_cpu_tests_ir_constant_reuse_off
    COMMAND $<TARGET_FILE:vitreo_cpu_tests>
            --gtest_filter=JitParityTest.*:JitParity64Test.*:IrEmit*
)
set_tests_properties(vitreo_cpu_tests_ir_constant_reuse_off PROPERTIES
    ENVIRONMENT "VITREO_JIT_IR=all;VITREO_JIT_IR_PASSES=15"
)

if(VITREO_ARCH_ARM64)
    add_test(
        NAME vitreo_cpu_tests_ir_x64_memory_linear
        COMMAND $<TARGET_FILE:vitreo_cpu_tests>
                --gtest_filter=IrEmit64Memory.*:IrX64Sse*
    )
    set_tests_properties(vitreo_cpu_tests_ir_x64_memory_linear PROPERTIES
        ENVIRONMENT "VITREO_JIT_IR=all;VITREO_JIT_LINEAR64=1;VITREO_TEST_IR_LINEAR64=1"
    )
endif()

# ------------------------------------------------------------------------------
# CPU: JIT 64-bit dispatch-gap guard
# ------------------------------------------------------------------------------
#
# A source scan, not a behavioural test: it reads the JIT dispatch switches as
# text and links no Vitreo library, so it gets its own target rather than
# forcing VITREO_SOURCE_DIR (and a rebuild of the whole CPU suite) onto
# vitreo_cpu_tests.
vitreo_add_test(NAME vitreo_jit_dispatch_gap_tests
    SOURCES
        cpu/test_jit_dispatch_gap.cpp
    COMPILE_DEFINITIONS
        VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

# ------------------------------------------------------------------------------
# CPU: JIT code-arena churn
# ------------------------------------------------------------------------------
#
# Shrinks the process-wide arena from a static initializer (the arena is
# created once, at the first JitCompiler), so it cannot share a process with
# vitreo_cpu_tests. Several dispatcher-shaped threads compile past the budget
# and re-execute a hot set; it prints refusals / retirements / deferrals and
# asserts that recycled bytes are never executed.
vitreo_add_test(NAME vitreo_jit_arena_churn_tests
    SOURCES
        cpu/test_jit_arena_churn.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
        vitreo_winapi_core
)

# The XState CONTEXT contract (InitializeContext(2), LocateXStateFeature,
# Get/SetXStateFeaturesMask, CopyContext, CONTEXT_XSTATE in Get/SetThreadContext)
# replayed against tools/oracle_probe/xstate_context_probe .expected/.x86.expected.
vitreo_add_test(NAME vitreo_xstate_context_tests
    SOURCES
        cpu/test_xstate_context.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
        vitreo_winapi_core
)
set_source_files_properties(cpu/test_xstate_context.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# icu.dll / icuuc.dll / icuin.dll against Windows' measured export tables
# (tools/oracle_probe/icu_exports), the NuGet ICU package entries and the
# ZIP reader they are extracted with.
vitreo_add_test(NAME vitreo_icu_tests
    SOURCES
        winapi/system/test_icu_modules.cpp
    DEPS
        vitreo_winapi_system
        vitreo_winapi_base
        vitreo_compression
)
set_source_files_properties(winapi/system/test_icu_modules.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(
    NAME vitreo_icu_exports_oracle_audit
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/gen_icu_exports.py --check
)

# Same static-initializer arena shaping (64 x 1 MB, 16 MB soft budget): live
# chunks stay within the soft budget, retired code is never entered, and
# recycled chunk pages leave phys_footprint.
vitreo_add_test(NAME vitreo_jit_arena_soft_budget_tests
    SOURCES
        cpu/test_jit_arena_soft_budget.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
        vitreo_winapi_core
)

# Cold memory slow-path footprint: its own process, because the corpus
# reports reserve the production 2^46 / 4 GiB guest-base windows.
vitreo_add_test(NAME vitreo_jit_cold_stub_footprint_tests
    SOURCES
        cpu/test_jit_cold_stub_footprint.cpp
        ${CMAKE_SOURCE_DIR}/src/runtime/execution/block_decoder.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
        vitreo_winapi_core
)

# Lazy cold memory stubs: its own process, because it retires arena chunks.
vitreo_add_test(NAME vitreo_jit_cold_lazy_tests
    SOURCES
        cpu/test_jit_cold_lazy.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
        vitreo_winapi_core
)

# ------------------------------------------------------------------------------
# CPU: JIT interpret-first tier (hot threshold)
# ------------------------------------------------------------------------------
#
# Drives run_execution_loop / run_guest_callback, so it needs the execution
# runtime, which vitreo_cpu_tests deliberately does not link.
vitreo_add_test(NAME vitreo_jit_hot_threshold_tests
    SOURCES
        cpu/test_jit_hot_threshold.cpp
        cpu/test_ir_x64_self_loop_threads.cpp
        cpu/test_jit_tier1_helpers.cpp
    DEPS
        vitreo_execution_runtime
        vitreo_winapi
        vitreo_windowing
        vitreo_graphics_core
        vitreo_graphics_shader
        vitreo_pe_loader
        vitreo_cpu_jit
        vitreo_memory
    FRAMEWORKS CoreFoundation CFNetwork Security
)


# ------------------------------------------------------------------------------
# PE loader
# ------------------------------------------------------------------------------

vitreo_add_test(NAME vitreo_pe_tests
    SOURCES
        pe/test_parser.cpp
        pe/test_manifest_info.cpp
        pe/test_version_info.cpp
        pe/test_mapper.cpp
        pe/test_image_placement.cpp
        pe/test_api_set_namespace.cpp
        pe/test_cor_image.cpp
        pe/test_relocations.cpp
        pe/test_imports.cpp
        pe/test_loader.cpp
        pe/test_load_config.cpp
        pe/test_tls_processor.cpp
        pe/test_teb_setup.cpp
        pe/test_wow64_side.cpp
    DEPS
        vitreo_pe_parser
        vitreo_pe_mapper
        vitreo_pe_reloc
        vitreo_pe_imports
        vitreo_pe_loader
        vitreo_cpu_jit  # load_config.cpp publishes the Guard CF dispatch stub
        vitreo_memory
)

# ------------------------------------------------------------------------------
# Graphics: shader translation and backend contracts
# ------------------------------------------------------------------------------
#
# Level 1 -- pure translation. Runs anywhere, needs no GPU: SM3/DXBC in, MSL or
# SPIR-V out, compared as data.

# DXIL (shader model 6): container, LLVM 3.7 bitcode reader and the
# lowering to the shader model 5.1 token stream, against dxc output from
# winoracle (tools/oracle_probe/d3d12_sm6/gen_d3d12_sm6.py).
vitreo_add_test(NAME vitreo_dxil_tests
    SOURCES
        graphics/test_dxil_reader.cpp
        graphics/test_dxil_lower.cpp
        graphics/test_dxil_loops.cpp
        graphics/test_dxil_mesh.cpp
        graphics/test_soft_float.cpp
    DEPS
        vitreo_graphics_core
        vitreo_graphics_shader
    COMPILE_DEFINITIONS
        VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

vitreo_add_test(NAME vitreo_graphics_tests
    SOURCES
        graphics/test_gpu_access.cpp
        gpu_device_test.cpp
        graphics/test_perf_diag.cpp
        graphics/test_present_rate.cpp
        graphics/test_frame_limit.cpp
        graphics/test_frame_generation.cpp
        graphics/test_gpu_busy.cpp
        graphics/test_binding_layout.cpp
        graphics/test_read_only_resources.cpp
        graphics/test_sm3_to_msl.cpp
        graphics/test_ff_vertex_layout.cpp
        graphics/test_ff_emulation_d3d_golden.cpp
        graphics/test_ff_emulation_gl.cpp
        graphics/test_d3d7_present.cpp
        ../src/winapi/graphics/ddraw/d3d7_present.cpp
        graphics/test_dxbc_to_spirv.cpp
        graphics/test_dxbc_to_spirv_stage_io.cpp
        graphics/test_dxbc_to_spirv_buffers_srv.cpp
        graphics/test_dxbc_to_spirv_buffers_uav.cpp
        graphics/test_dxbc_to_spirv_alu_float.cpp
        graphics/test_dxbc_to_spirv_alu_unary.cpp
        graphics/test_dxbc_to_spirv_alu_integer.cpp
        graphics/test_dxbc_to_spirv_bits_convert.cpp
        graphics/test_dxbc_to_spirv_control_flow.cpp
        graphics/test_dxbc_to_spirv_texture_sample.cpp
        graphics/test_dxbc_tiled_status.cpp
        graphics/test_dxbc_to_spirv_texture_fetch.cpp
        graphics/test_dxbc_to_spirv_geometry.cpp
        graphics/test_dxbc_to_spirv_compute.cpp
        graphics/test_dxbc_to_spirv_pixel_uav.cpp
        graphics/test_dxbc_to_spirv_oracle_blobs.cpp
        graphics/test_raster_emulation.cpp
        graphics/test_dxbc_sm51.cpp
        graphics/test_gsso_models.cpp
        graphics/test_pipeline_stats_models.cpp
        graphics/test_soft_double.cpp
        graphics/test_block_recycler.cpp
        graphics/test_translation_cache.cpp
        graphics/test_packed_bytes.cpp
        graphics/test_msl_minmax_fence.cpp
    DEPS
        vitreo_graphics_core
        vitreo_graphics_shader
    # test_soft_double.cpp reads WARP's words from
    # tools/oracle_probe/d3d11_doubles_probe.expected.
    COMPILE_DEFINITIONS
        VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

# Level 3 -- platform adapter. Handing generated MSL to a real Metal device is
# the only way to prove it actually compiles, so this one needs the GPU backend
# and is kept apart from the translation tests rather than forcing Metal into
# their link.
if(APPLE)
    set_source_files_properties(graphics/test_metal_vertex_bindings.mm graphics/test_metal_surface_texture.mm
        graphics/test_placed_texture_compression.mm graphics/test_discard_marker.mm
        graphics/test_pixel_format_view_usage.mm graphics/test_direct_display.mm
        graphics/test_texture_bounds.mm graphics/test_frame_interpolator.mm
        graphics/test_frame_pacer.mm graphics/test_frame_generation_presents.mm
        PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    vitreo_add_test(NAME vitreo_graphics_metal_tests
        SOURCES
            graphics/test_texture_bounds.mm
            graphics/test_generated_msl_compiles.cpp
            graphics/test_msl_stage_links.cpp
            graphics/test_raster_emulation_metal.cpp
            graphics/test_ff_emulation_gl_metal.cpp
            graphics/test_ff_emulation_d3d_metal.cpp
            graphics/test_metal_readback.cpp
            graphics/test_metal_swapchain_layers.mm
            graphics/test_frame_interpolator.mm
            graphics/test_frame_pacer.mm
            graphics/test_frame_generation_presents.mm
            graphics/test_direct_display.mm
            graphics/test_metal_shared_resource.cpp
            graphics/test_metal_surface_texture.mm
            graphics/test_indirect_args.cpp
            graphics/test_descriptor_tables.cpp
            graphics/test_descriptor_table_residency.mm
            graphics/test_spirv_robust_access.cpp
            graphics/test_spirv_vertex_pull.cpp
            graphics/test_spirv_geometry_stage.cpp
            graphics/test_spirv_tessellation_stage.cpp
            graphics/test_spirv_depth_bounds.cpp
            graphics/test_spirv_specialize.cpp
            graphics/test_timeline_fence.cpp
            graphics/test_gpu_timestamp.cpp
            graphics/test_compute_fence.cpp
            graphics/test_compute_batch.mm
            graphics/test_uav_compression.mm
            graphics/test_untracked_heaps.mm
            graphics/test_stage_fences.mm
            graphics/test_fold_blits.mm
            graphics/test_metal_vertex_bindings.mm
            graphics/test_metal_memory_floor.cpp
            graphics/test_autorelease_scope.mm
            graphics/test_handle_root_memo.mm
            graphics/test_gpu_watch.cpp
            graphics/test_gpu_watch_stall.mm
            graphics/test_loop_guard.cpp
            graphics/test_texture_zero_init.cpp
            graphics/test_volume_layered_rt.cpp
            graphics/test_typed_buffer_offset.cpp
            graphics/test_command_list.cpp
            graphics/test_copy_buffer_region.cpp
            graphics/test_metal_buffer_pool.cpp
            graphics/test_metal_buffer_rename.cpp
            graphics/test_stream_out_repack.cpp
            graphics/test_uav_counter.cpp
            graphics/test_pixel_uav.cpp
            graphics/test_render_pass_merge.cpp
            graphics/test_placed_texture_compression.mm
            graphics/test_discard_marker.mm
            graphics/test_pixel_format_view_usage.mm
            graphics/test_concurrent_compute.cpp
            graphics/test_depth_free_pass.mm
            graphics/test_deferred_pipeline.cpp
            graphics/test_library_store.cpp
            graphics/test_delta_record.cpp
            graphics/test_texture_view_memo.cpp
            graphics/test_texture1d.cpp
            graphics/test_depth_stencil_readback.cpp
            graphics/test_border_colour.cpp
            graphics/test_gather_compare.cpp
            graphics/test_integer_conversion_gpu.cpp
            graphics/test_shader_alu_gpu.cpp
            graphics/test_shader_double_gpu.cpp
            graphics/test_typed_uav_ordering_gpu.cpp
            graphics/test_resource_ops_gpu.cpp
            graphics/test_occlusion_gpu.cpp
            graphics/test_fl111_gpu.cpp
            graphics/test_logic_op_targets_gpu.cpp
            graphics/test_ps_uav_msaa_gpu.cpp
            graphics/test_centroid_inputs_gpu.cpp
            graphics/test_classlink_gpu.cpp
            graphics/test_pipeline_stats_gpu.cpp
            graphics/test_view_line_gpu.cpp
            graphics/test_minmax_gpu.cpp
            graphics/test_system_values.cpp
            graphics/test_tessellation.cpp
            graphics/test_gsso_gpu.cpp
            graphics/test_tiled_resources_gpu.cpp
            graphics/test_format_422_gpu.cpp
            graphics/test_d3d7_present_metal.cpp
            ../src/winapi/graphics/ddraw/d3d7_present.cpp
            graphics/test_sm51_gpu.cpp
            # Last: once a process has independent queue work, it has it for good.
            graphics/test_independent_queue_work.cpp
        DEPS
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
        # test_metal_surface_texture.mm makes CVPixelBuffer-backed IOSurfaces.
        FRAMEWORKS CoreVideo IOSurface Foundation
        # test_sm51_gpu.cpp reads WARP's output from
        # tools/oracle_probe/d3d12_sm51_exec_probe.expected.
        COMPILE_DEFINITIONS
            VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )

    # Vulkan command buffers recorded on several guest threads: the frame cost
    # benchmark and the lifetime tests of what recording shares.
    vitreo_add_test(NAME vitreo_vulkan_recording_tests
        SOURCES
            winapi/vulkan/test_vulkan_recording.cpp
            winapi/vulkan/test_vulkan_draw_state.cpp
            winapi/vulkan/test_vulkan_set_lifetimes.cpp
            winapi/vulkan/test_vulkan_descriptors.cpp
            winapi/vulkan/test_vulkan_query_copies.cpp
            winapi/vulkan/test_vulkan_barriers.cpp
            winapi/vulkan/test_vulkan_tessellation.cpp
            winapi/vulkan/test_vulkan_vertex_fetch.cpp
            winapi/vulkan/test_vulkan_frame_generation.mm
        DEPS
            vitreo_winapi
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
        FRAMEWORKS CoreFoundation CFNetwork Security
    )
    set_source_files_properties(winapi/vulkan/test_vulkan_frame_generation.mm
        PROPERTIES COMPILE_OPTIONS -fobjc-arc)

    # D3D12 command lists executed on the GPU: the d3d12 front-end AND Metal.
    vitreo_add_test(NAME vitreo_d3d12_metal_tests
        SOURCES
            winapi/d3d12/test_d3d12_metal.cpp
            winapi/d3d12/test_d3d12_dxil_metal.cpp
            winapi/d3d12/test_d3d12_concurrent_pso.cpp
            winapi/d3d12/test_d3d12_fence_wait.cpp
            winapi/d3d12/test_d3d12_pso_refusal.cpp
            winapi/d3d12/test_d3d12_pso_targets.cpp
            winapi/d3d12/test_d3d12_frame_bench.cpp
            winapi/d3d12/test_d3d12_in_chain.cpp
            winapi/d3d12/test_d3d12_recording_arena.cpp
            winapi/d3d12/test_d3d12_pso_replay.cpp
            winapi/d3d12/test_d3d12_drawn_pipelines.cpp
            winapi/d3d12/test_d3d12_pso_memory.cpp
        DEPS
            vitreo_winapi
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
        FRAMEWORKS CoreFoundation CFNetwork Security
        # test_d3d12_dxil_metal.cpp reads WARP's output from
        # tests/oracle_data/d3d12_sm6_exec_probe.expected.
        COMPILE_DEFINITIONS
            VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )

    # Pipeline-creation benchmark over VITREO_D3D12_DUMP_PSOS directories
    # (tests/tools/d3d12_pso_replay.cpp). A tool, not a test.
    add_executable(vitreo_d3d12_pso_replay tools/d3d12_pso_replay.cpp)
    if(VITREO_X64_GUEST_LINK_OPTIONS)
        target_link_options(vitreo_d3d12_pso_replay PRIVATE ${VITREO_X64_GUEST_LINK_OPTIONS})
    endif()
    target_include_directories(vitreo_d3d12_pso_replay PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(vitreo_d3d12_pso_replay PRIVATE
        vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
        vitreo_graphics_metal vitreo_pe_loader vitreo_memory vitreo_cpu_jit
        "-framework CoreFoundation" "-framework CFNetwork" "-framework Security")
    # Metal library compile timing over MSL files (tests/tools/metal_compile_bench.mm).
    add_executable(vitreo_metal_compile_bench tools/metal_compile_bench.mm)
    target_compile_options(vitreo_metal_compile_bench PRIVATE -fobjc-arc)
    target_link_libraries(vitreo_metal_compile_bench PRIVATE
        "-framework Foundation" "-framework Metal")

    # Direct3D 7 submission needs the ddraw front-end AND a real GPU, so it
    # cannot live in either vitreo_winapi_tests (no Metal) or the graphics
    # translation tests (no winapi).
    vitreo_add_test(NAME vitreo_ddraw_metal_tests
        SOURCES
            winapi/ddraw/test_ddraw_d3d7_metal.cpp
            winapi/graphics/test_gl_pixel_formats_metal.cpp
            winapi/graphics/test_gl_drawable.cpp
            winapi/graphics/test_gl_draw.cpp
            winapi/graphics/test_gl_raster.cpp
            winapi/graphics/test_gl_texture_metal.cpp
            winapi/graphics/test_gl_pixels_metal.cpp
            winapi/graphics/test_gl_display_list_metal.cpp
            winapi/graphics/test_gl_extensions_metal.cpp
        DEPS
            vitreo_winapi
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
        FRAMEWORKS CoreFoundation CFNetwork Security
    )

    # The D3D11 front-end on the real Metal backend, through the guest entry
    # points: what neither the mock-backend D3D11 tests nor the backend's own
    # GPU tests see (UE's colour-LUT bake through the geometry-shader
    # emulation into a Texture3D RTV).
    vitreo_add_test(NAME vitreo_d3d11_metal_tests
        SOURCES
            winapi/d3d11/test_d3d11_metal.cpp
            winapi/d3d11/test_d3d11_metal_typed_buffer_readers.cpp
            winapi/d3d11/test_d3d11_metal_table_slots.cpp
            winapi/d3d11/test_d3d11_metal_typed_buffer_views.cpp
            winapi/d3d11/test_d3d11_metal_vt_readback.cpp
            winapi/d3d11/test_d3d11_metal_vt_pixel_atomics.cpp
            winapi/d3d11/test_d3d11_metal_vt_textures.cpp
            winapi/d3d11/test_d3d11_metal_vt_dump.cpp
            winapi/d3d11/test_d3d11_metal_array_windows.cpp
            winapi/d3d11/test_d3d11_metal_threading.cpp
            winapi/d3d11/test_d3d11_metal_deferred_translate.cpp
            winapi/d3d11/test_d3d11_capture_replay.cpp
            winapi/d3d11/test_d3d11_frame_bench.cpp
            winapi/d3d11/test_d3d11_metal_cs_thread.cpp
            winapi/d3d11/test_d3d11_metal_media.mm
            winapi/d3d11/test_d3d11_frame_generation.mm
        DEPS
            vitreo_winapi
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
        FRAMEWORKS CoreFoundation CFNetwork Security CoreVideo IOSurface Foundation
    )
    set_source_files_properties(winapi/d3d11/test_d3d11_metal_media.mm winapi/d3d11/test_d3d11_frame_generation.mm
        PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    # Expected files (Windows' own output) the scenes replay.
    target_compile_definitions(vitreo_d3d11_metal_tests PRIVATE
        VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data")

    # Media Foundation's D3D11 mode on the real D3D11 front-end and Metal
    # backend (zero-copy surfaces, pixels, copies, lifetime, the bench).
    vitreo_add_test(NAME vitreo_mf_metal_tests
        SOURCES
            winapi/media/metal/test_mf_d3d_metal.cpp
            winapi/media/metal/test_mf_vp_d3d_metal.cpp
            winapi/media/metal/bench_mft_d3d.cpp
            media/mf_test_media.mm
            media/mpeg_audio_frames.cpp
            media/iso_bmff_writer.cpp
            media/mf_test_containers.mm
        DEPS
            vitreo_winapi
            vitreo_media
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
            vitreo_execution_runtime
        FRAMEWORKS CoreFoundation CFNetwork Security Foundation VideoToolbox CoreMedia CoreVideo AudioToolbox IOSurface
    )
    target_compile_definitions(vitreo_mf_metal_tests PRIVATE
        VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data")
endif()

# Scene comparison. Runs the same D3D program on native Windows and under
# Vitreo, then compares the rendered pixels. The levels above cannot see a
# defect that needs the real D3D9 front-end, the real Metal backend, and an
# actual draw all at once, which is where the vertex-buffer rotation
# regression lived.
#
# The scene runner is a Win32 binary, so it needs the mingw cross-compiler.
# When any prerequisite is missing the tests skip themselves rather than fail.
if(APPLE)
    find_program(VITREO_MINGW_CC i686-w64-mingw32-gcc)
    find_program(VITREO_MINGW64_CC x86_64-w64-mingw32-gcc)
    find_program(VITREO_SSH_EXE ssh)
    find_program(VITREO_SCP_EXE scp)
    set(VITREO_WINDOWS_ORACLE_HOST "" CACHE STRING
        "SSH host for native Windows scene comparison")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/d3d9_oracle/d3d9_scene_runner.c")

    if(VITREO_MINGW_CC)
        set(_oracle_runner ${CMAKE_CURRENT_BINARY_DIR}/d3d9_scene_runner.exe)
        add_custom_command(
            OUTPUT ${_oracle_runner}
            COMMAND ${VITREO_MINGW_CC} -O1 -o ${_oracle_runner}
                    ${CMAKE_CURRENT_SOURCE_DIR}/d3d9_oracle/d3d9_scene_runner.c
                    -ld3d9 -lgdi32 -luser32
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/d3d9_oracle/d3d9_scene_runner.c
            COMMENT "Building D3D9 oracle scene runner (win32)"
            VERBATIM
        )
        add_custom_target(vitreo_d3d9_oracle_runner DEPENDS ${_oracle_runner})

        set(_present_runner ${CMAKE_CURRENT_BINARY_DIR}/d3d9_present_runner.exe)
        add_custom_command(
            OUTPUT ${_present_runner}
            COMMAND ${VITREO_MINGW_CC} -O1 -o ${_present_runner}
                    ${CMAKE_CURRENT_SOURCE_DIR}/d3d9_oracle/d3d9_present_runner.c
                    -ld3d9 -lgdi32 -luser32
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/d3d9_oracle/d3d9_present_runner.c
            COMMENT "Building D3D9 present oracle runner (win32)"
            VERBATIM
        )
        add_custom_target(vitreo_d3d9_present_runner DEPENDS ${_present_runner})

        set(_d3d11_oracle_runner
            ${CMAKE_CURRENT_BINARY_DIR}/d3d11_scene_runner.exe)
        add_custom_command(
            OUTPUT ${_d3d11_oracle_runner}
            COMMAND ${VITREO_MINGW_CC} -O1 -Wall -Wextra
                    -o ${_d3d11_oracle_runner}
                    ${CMAKE_CURRENT_SOURCE_DIR}/d3d11_oracle/d3d11_scene_runner.c
                    -ld3d11
            DEPENDS
                    ${CMAKE_CURRENT_SOURCE_DIR}/d3d11_oracle/d3d11_scene_runner.c
                    ${CMAKE_CURRENT_SOURCE_DIR}/d3d11_oracle/d3d11_shaders.h
                    ${CMAKE_CURRENT_SOURCE_DIR}/graphics/system_value_shaders.h
                    ${CMAKE_CURRENT_SOURCE_DIR}/graphics/gs_sm5_shaders.h
                    ${CMAKE_CURRENT_SOURCE_DIR}/graphics/compute_readback_shaders.h
                    ${CMAKE_CURRENT_SOURCE_DIR}/graphics/tessellation_shaders.h
            COMMENT "Building D3D11 scene runner (win32)"
            VERBATIM
        )
        add_custom_target(vitreo_d3d11_oracle_runner
            DEPENDS ${_d3d11_oracle_runner})

        # Timing-contract probe. Built here rather than hand-compiled so the
        # same binary can be run under Vitreo and on Windows, and the two
        # outputs diffed.
        set(_timing_runner ${CMAKE_CURRENT_BINARY_DIR}/timing_runner.exe)
        add_custom_command(
            OUTPUT ${_timing_runner}
            COMMAND ${VITREO_MINGW_CC} -O1 -Wall -Wextra -o ${_timing_runner}
                    ${CMAKE_CURRENT_SOURCE_DIR}/timing_oracle/timing_runner.c
                    -lwinmm -luser32
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/timing_oracle/timing_runner.c
            COMMENT "Building timing contract runner (win32)"
            VERBATIM
        )
        add_custom_target(vitreo_timing_runner DEPENDS ${_timing_runner})
    else()
        set(_oracle_runner "")
        set(_present_runner "")
        set(_d3d11_oracle_runner "")
        message(STATUS
            "i686-w64-mingw32-gcc not found: D3D9 scene comparison will skip")
    endif()

    if(NOT VITREO_SSH_EXE)
        set(VITREO_SSH_EXE "ssh")
    endif()
    if(NOT VITREO_SCP_EXE)
        set(VITREO_SCP_EXE "scp")
    endif()

    vitreo_add_test(NAME vitreo_d3d9_oracle_tests
        SOURCES
            d3d9_oracle/test_d3d9_oracle.cpp
            d3d9_oracle/d3d9_oracle_compare.cpp
            d3d9_oracle/d3d9_present_oracle.cpp
            d3d9_oracle/test_d3d9_present_oracle.cpp
        DEPS
            vitreo_base
        COMPILE_OPTIONS
            -I${CMAKE_CURRENT_SOURCE_DIR}/d3d9_oracle
    )
    target_compile_definitions(vitreo_d3d9_oracle_tests PRIVATE
        VITREO_ORACLE_RUNNER_EXE="${_oracle_runner}"
        VITREO_PRESENT_RUNNER_EXE="${_present_runner}"
        VITREO_ORACLE_VITREO_EXE="$<TARGET_FILE:vitreo>"
        VITREO_ORACLE_SSH_EXE="${VITREO_SSH_EXE}"
        VITREO_ORACLE_SCP_EXE="${VITREO_SCP_EXE}"
        VITREO_ORACLE_WINDOWS_HOST="${VITREO_WINDOWS_ORACLE_HOST}"
    )
    add_dependencies(vitreo_d3d9_oracle_tests vitreo)
    if(VITREO_MINGW_CC)
        add_dependencies(vitreo_d3d9_oracle_tests vitreo_d3d9_oracle_runner)
        add_dependencies(vitreo_d3d9_oracle_tests vitreo_d3d9_present_runner)
    endif()

    vitreo_add_test(NAME vitreo_d3d11_oracle_tests
        SOURCES
            d3d11_oracle/test_d3d11_oracle.cpp
            d3d11_oracle/d3d11_oracle_compare.cpp
            graphics_oracle/image_compare.cpp
        DEPS
            vitreo_base
        COMPILE_OPTIONS
            -I${CMAKE_CURRENT_SOURCE_DIR}/d3d11_oracle
            -I${CMAKE_CURRENT_SOURCE_DIR}/graphics_oracle
    )
    target_compile_definitions(vitreo_d3d11_oracle_tests PRIVATE
        VITREO_D3D11_ORACLE_RUNNER_EXE="${_d3d11_oracle_runner}"
        VITREO_ORACLE_VITREO_EXE="$<TARGET_FILE:vitreo>"
        VITREO_ORACLE_SSH_EXE="${VITREO_SSH_EXE}"
        VITREO_ORACLE_SCP_EXE="${VITREO_SCP_EXE}"
        VITREO_ORACLE_WINDOWS_HOST="${VITREO_WINDOWS_ORACLE_HOST}"
    )
    add_dependencies(vitreo_d3d11_oracle_tests vitreo)
    if(VITREO_MINGW_CC)
        add_dependencies(vitreo_d3d11_oracle_tests
            vitreo_d3d11_oracle_runner)
    endif()
    endif()
endif()

# ------------------------------------------------------------------------------
# WinAPI core: ABI, marshaling, thunk registration
# ------------------------------------------------------------------------------
#
# Links the call mechanics without a single DLL implementation, which is what
# proves they are separable. test_thunk_dispatch stays in vitreo_winapi_tests
# because it dispatches through a real kernel32 export.

vitreo_add_test(NAME vitreo_winapi_core_tests
    SOURCES
        winapi/test_thunk.cpp
        winapi/test_export_table.cpp
        winapi/test_scratch_fixtures.cpp
        winapi/test_marshaler_call_context.cpp
        winapi/test_guest_text.cpp
        winapi/test_guid.cpp
        winapi/graphics/test_dxgi_format_traits.cpp
        # PathCch* is pure string algebra in a header, so it links against the
        # marshalling core alone -- no runtime, which is what keeps this binary
        # narrow enough to be evidence.
        winapi/kernel32/test_pathcch.cpp
    DEPS
        vitreo_winapi_core
)

# ------------------------------------------------------------------------------
# IPC and NT synchronization
# ------------------------------------------------------------------------------
#
# These link the IPC and sync primitives alone -- no WinAPI. That is the point:
# it is what proves those modules do not depend on kernel32.

vitreo_add_test(NAME vitreo_ipc_tests
    SOURCES
        ipc/test_stage0_backed_memory.cpp
        ipc/test_stage1_process_handle.cpp
        ipc/test_stage4_named_pipe.cpp
        ipc/test_hwnd_registry.cpp
        ipc/test_com_class_registry.cpp
        ipc/test_process_registry.cpp
        ipc/test_window_activity.cpp
        ipc/test_process_session.cpp
        ipc/test_shared_job.cpp
        ntsync/test_ntsync.cpp
        ntsync/test_wait_attrib.cpp
    DEPS
        vitreo_ipc
        vitreo_sync_core
        vitreo_memory
)

# test_stage2_shared_mapping, test_stage3_named_sync, and test_remote_memory
# drive these primitives through kernel32's mapping/sync/remote-memory APIs,
# so they are WinAPI adapter tests and live in vitreo_winapi_tests. Keeping
# them out of the target above is what lets its narrow linkage keep proving
# that the IPC primitives need no WinAPI.

# ------------------------------------------------------------------------------
# Windowing model
# ------------------------------------------------------------------------------

vitreo_add_test(NAME vitreo_windowing_tests
    SOURCES
        windowing/test_hwnd.cpp
        windowing/test_message_queue.cpp
        windowing/test_user_preferences.cpp
        windowing/test_message_box_layout.cpp
        windowing/test_cocoa_bridge.cpp
        windowing/test_cocoa_bridge_host_policy.cpp
        windowing/test_cocoa_app_session.mm
        windowing/test_dock_session_election.cpp
        windowing/test_guest_quit.cpp
        windowing/test_cocoa_bridge_window_lifecycle.cpp
        windowing/test_cocoa_bridge_owned_dialogs.cpp
        windowing/test_cocoa_bridge_window_surface.cpp
        windowing/test_cocoa_bridge_key_window.cpp
        windowing/test_cocoa_bridge_input.cpp
        windowing/test_cocoa_bridge_hosted_peer_view.cpp
        windowing/test_cocoa_bridge_hosted_peer_grow.cpp
        windowing/test_cocoa_bridge_controls.cpp
        windowing/test_native_editing_focus.mm
        windowing/test_tree_controller_ownership.mm
        windowing/test_button_command_notify.mm
        windowing/test_syslink_markup.cpp
        windowing/test_control_font_face.mm
        windowing/test_oem_bitmaps.mm
        windowing/test_capsule_panel.mm
        windowing/test_native_chrome_input.mm
        windowing/test_cursor_warp_deltas.mm
        windowing/test_window_presentation.cpp
        windowing/test_exclusive_display_content.mm
        windowing/test_app_icon_presentation.mm
        windowing/test_animated_cursor.cpp
    DEPS
        vitreo_windowing
        vitreo_graphics_core
        vitreo_memory
    NO_DISCOVER
)
# POST_BUILD discovery runs this AppKit binary during ordinary cmake --build.
# That puts a Dock app up and looks like the suite is launching itself.
# Discover at ctest time instead, as a child process.
gtest_discover_tests(vitreo_windowing_tests
    DISCOVERY_MODE PRE_TEST
    DISCOVERY_TIMEOUT 30
    PROPERTIES ENVIRONMENT "VITREO_MACOS_PROCESS_ROLE=child"
)

# ------------------------------------------------------------------------------
# WinAPI
# ------------------------------------------------------------------------------
#
# One binary per DLL is the destination, but every WinAPI
# implementation is compiled into the single vitreo_winapi target today, so
# splitting these further would not narrow linkage -- it would only multiply
# copies of the same whole-runtime link. They are split once vitreo_winapi is.

vitreo_add_test(NAME vitreo_winapi_tests
    SOURCES
        # Session-child role before any test creates a window: no Dock tile.
        winapi/test_default_child_process_role.cpp
        winapi/test_host_fp_environment.cpp
        # Diagnostic-output hygiene: this binary already links the execution
        # runtime that owns the hostcall ring, so the notice-rate contract is
        # checkable here without a second heavy link.
        runtime/test_hostcall_ring_notice.cpp
        runtime/test_compat_capture.cpp
        runtime/test_stack_guard_growth.cpp
        winapi/test_thunk_dispatch.cpp
        winapi/kernel32/test_pathcch_thunks.cpp
        winapi/test_small_dlls_cpuz.cpp
        winapi/iphlpapi/test_iphlpapi_adapters.cpp
        winapi/iphlpapi/test_iphlpapi_legacy.cpp
        ipc/test_stage2_shared_mapping.cpp
        ipc/test_stage3_named_sync.cpp
        ipc/test_remote_memory.cpp
        winapi/msxml/test_xml_dom.cpp
        winapi/msxml/test_msxml_last_error.cpp
        winapi/msxml/test_msxml_document2.cpp
        winapi/gdiplus/test_image_decode.cpp
        winapi/kernel32/test_error.cpp
        winapi/kernel32/test_format_message.cpp
        winapi/test_critical_section_accel.cpp
        winapi/test_critical_section_x64_guest_stress.cpp
        winapi/test_critical_section_x86_guest_stress.cpp
        # Test-build-only seam: the hooked instantiation of the accelerated
        # LeaveCriticalSection (never compiled into vitreo_winapi).
        winapi/critical_section_test_seam.cpp
        winapi/kernel32/test_delete_file.cpp
        winapi/kernel32/test_movefile_open_target.cpp
        winapi/kernel32/test_delete_on_close.cpp
        winapi/kernel32/test_handle.cpp
        winapi/kernel32/test_vmem.cpp
        winapi/kernel32/test_vmem_reserve.cpp
        winapi/kernel32/test_vmem_placeholder.cpp
        winapi/kernel32/test_vmem_host_memory_floor.cpp
        winapi/kernel32/test_vmem_free.cpp
        winapi/kernel32/test_vmem_protect.cpp
        winapi/kernel32/test_vmem_discard.cpp
        winapi/kernel32/test_directory_changes.cpp
        winapi/kernel32/test_vmem_write_watch.cpp
        winapi/kernel32/test_heap.cpp
        winapi/kernel32/test_heap_ext.cpp
        winapi/kernel32/test_copyfile_exports.cpp
        winapi/kernel32/test_copyfile_engine.cpp
        winapi/kernel32/test_enum_resource_names_exports.cpp
        winapi/kernel32/test_resource_x64.cpp
        winapi/kernel32/test_thread_affinity.cpp
        winapi/kernel32/test_processor_topology.cpp
        winapi/kernel32/test_hardware_description.cpp
        winapi/kernel32/test_machine_identity_registry.cpp
        winapi/kernel32/test_virtual_firmware.cpp
        winapi/kernel32/test_thread_stack_limits.cpp
        winapi/kernel32/test_enum_process_modules.cpp
        winapi/kernel32/test_thread_error_mode.cpp
        winapi/kernel32/test_process_affinity_mask.cpp
        winapi/kernel32/test_file.cpp
        winapi/kernel32/test_file_console_bridge.cpp
        winapi/kernel32/test_file_info_by_handle_ex.cpp
        winapi/kernel32/test_file_inherited_pipe_handles.cpp
        winapi/kernel32/test_file_create_semantics.cpp
        winapi/ntdll/test_vfs_status.cpp
        winapi/kernel32/test_file_inherited_pipe_transfer.cpp
        winapi/kernel32/test_file_named_pipe.cpp
        winapi/kernel32/test_file_overlapped_pipe_write.cpp
        winapi/kernel32/test_file_overlapped_pipe_write_service.cpp
        winapi/kernel32/test_file_pipe_transact.cpp
        winapi/kernel32/test_named_pipe_exports.cpp
        winapi/kernel32/test_pipe_name_forms.cpp
        winapi/kernel32/test_read_split_buffer.cpp
        winapi/kernel32/test_file_name_information.cpp
        winapi/kernel32/test_pipe_peer_close.cpp
        winapi/kernel32/test_file_information.cpp
        winapi/kernel32/test_disk_free_space.cpp
        winapi/kernel32/test_disk_space_contract.cpp
        winapi/kernel32/test_final_path_by_handle.cpp
        winapi/kernel32/test_volume_names.cpp
        winapi/kernel32/test_comm_port.cpp
        winapi/setupapi/test_setup_classes.cpp
        winapi/kernel32/test_fileio.cpp
        winapi/kernel32/test_console.cpp
        winapi/kernel32/test_string_conv.cpp
        winapi/kernel32/test_codepage_convert.cpp
        winapi/kernel32/test_slist.cpp
        winapi/kernel32/test_module.cpp
        winapi/kernel32/test_module_synthetic_image.cpp
        winapi/kernel32/test_module_exports.cpp
        winapi/kernel32/test_module_load_library.cpp
        winapi/kernel32/test_module_lifetime.cpp
        winapi/kernel32/test_module_dll_notification.cpp
        winapi/kernel32/test_module_thread_callbacks.cpp
        winapi/kernel32/test_module_static_tls.cpp
        winapi/kernel32/test_module_import_cycles.cpp
        winapi/kernel32/test_runtime_function_lookup.cpp
        winapi/kernel32/test_process.cpp
        winapi/kernel32/test_virtual_query.cpp
        winapi/kernel32/test_environment.cpp
        winapi/kernel32/test_tls.cpp
        winapi/kernel32/test_m1e_kernel32.cpp
        winapi/kernel32/test_kernel32_retained_state.cpp
        winapi/kernel32/test_filepos.cpp
        winapi/kernel32/test_sync.cpp
        winapi/kernel32/test_sync_event.cpp
        winapi/kernel32/test_sync_wait.cpp
        winapi/kernel32/test_sync_wait_on_address_sleep.cpp
        winapi/kernel32/test_sync_semaphore.cpp
        winapi/kernel32/test_sync_waitable_timer.cpp
        winapi/kernel32/test_sync_thunks.cpp
        winapi/kernel32/test_sync_access_oracle.cpp
        winapi/kernel32/test_sync_parked_waiters.cpp
        winapi/kernel32/test_srw_word.cpp
        winapi/kernel32/test_thread.cpp
        winapi/kernel32/test_thread_suspend.cpp
        winapi/kernel32/test_hidden_work.cpp
        winapi/kernel32/test_loader_lock.cpp
        winapi/kernel32/test_threadpool.cpp
        winapi/kernel32/test_critical_section.cpp
        winapi/kernel32/test_critical_section_contract.cpp
        winapi/kernel32/test_wait_on_address.cpp
        winapi/kernel32/test_sysinfo.cpp
        winapi/kernel32/test_verify_version_info.cpp
        winapi/kernel32/test_wow64_fsredir.cpp
        winapi/kernel32/test_system_programs.cpp
        winapi/kernel32/test_cmd_interpreter.cpp
        winapi/kernel32/test_batch_and_links.cpp
        winapi/kernel32/test_fiber_fls.cpp
        winapi/kernel32/test_file_mapping.cpp
        winapi/test_thread_local_size.cpp
        winapi/kernel32/test_section_generic_access.cpp
        winapi/kernel32/test_file_search.cpp
        winapi/kernel32/test_global_local.cpp
        winapi/kernel32/test_time.cpp
        winapi/kernel32/test_kuser_shared_data.cpp
        winapi/kernel32/test_locale_string.cpp
        winapi/kernel32/test_nls_locale.cpp
        winapi/kernel32/test_nls_sort.cpp
        winapi/kernel32/test_compare_string_ordinal.cpp
        winapi/kernel32/test_normalization.cpp
        winapi/kernel32/test_nsis_nsdialogs.cpp
        winapi/kernel32/test_kernel32_cpuz.cpp
        winapi/kernel32/test_kernel32_cpuz_waits.cpp
        winapi/kernel32/test_kernel32_cpuz_jobs.cpp
        winapi/kernel32/test_time_zone_year.cpp
        winapi/kernel32/test_time_zone_registry.cpp
        winapi/kernel32/test_kernel32_cpuz_iocp.cpp
        winapi/kernel32/test_kernel32_cpuz_overlapped_pipes.cpp
        winapi/kernel32/test_kernel32_cpuz_exceptions_stack.cpp
        winapi/kernel32/test_kernel32_cpuz_init_once.cpp
        winapi/kernel32/test_kernel32_cpuz_module_resources.cpp
        winapi/kernel32/test_actctx.cpp
        winapi/kernel32/test_kernel32_cpuz_process_environment.cpp
        winapi/kernel32/test_kernel32_cpuz_process.cpp
        winapi/kernel32/test_kernel32_cpuz_toolhelp.cpp
        winapi/kernel32/test_kernel32_cpuz_paths.cpp
        winapi/kernel32/test_kernel32_cpuz_profile_atoms.cpp
        winapi/kernel32/test_profile_api.cpp
        winapi/kernel32/test_vectored_exception.cpp
        winapi/ntdll/test_ntdll.cpp
        winapi/ntdll/test_ntdll_ext.cpp
        winapi/ntdll/test_ntdll_ext_virtual_memory.cpp
        winapi/ntdll/test_ntdll_ext_exports.cpp
        winapi/ntdll/test_ldr_modules.cpp
        winapi/ntdll/test_ntdll_crt.cpp
        winapi/ntdll/test_rtl_strings.cpp
        winapi/ntdll/test_rtl_staples.cpp
        winapi/ntdll/test_ntdll_ext_unwind_frames.cpp
        winapi/ntdll/test_ntdll_ext_unwind_saves.cpp
        winapi/ntdll/test_ntdll_ext_directory_query.cpp
        winapi/ntdll/test_name_expression.cpp
        winapi/ntdll/test_ntdll_ext_file.cpp
        winapi/ntdll/test_nt_create_file_oa.cpp
        winapi/ntdll/test_nt_create_section_oa.cpp
        winapi/ntdll/test_ntdll_ext_sections.cpp
        winapi/ntdll/test_ntdll_ext_thread_context.cpp
        winapi/ntdll/test_nt_alert_wait.cpp
        winapi/ntdll/test_nt_wait_single.cpp
        winapi/user32/test_window_class.cpp
        winapi/user32/test_kbd_layout_dll.cpp
        winapi/user32/test_window.cpp
        winapi/user32/test_message_send.cpp
        winapi/user32/test_richedit.cpp
        winapi/user32/test_button_bcm.cpp
        winapi/user32/test_button_command_link.cpp
        winapi/user32/test_tab_control.cpp
        winapi/user32/test_header_control.cpp
        winapi/user32/test_treeview_control.cpp
        winapi/user32/test_toolbar_control.cpp
        winapi/user32/test_statusbar_control.cpp
        winapi/user32/test_trackbar_control.cpp
        winapi/user32/test_show_window.cpp
        winapi/user32/test_message_loop.cpp
        winapi/user32/test_low_level_hooks.cpp
        winapi/user32/test_message_wait.cpp
        winapi/user32/test_input_contracts.cpp
        winapi/user32/test_wine_staples_user32.cpp
        winapi/user32/test_mouse_in_pointer.cpp
        winapi/user32/test_def_window_proc.cpp
        winapi/user32/test_nc_hit_test.cpp
        winapi/user32/test_set_cursor.cpp
        winapi/user32/test_button_focus.cpp
        winapi/user32/test_def_dlg_proc.cpp
        winapi/user32/test_combobox_geometry.cpp
        winapi/user32/test_listbox_selection.cpp
        winapi/user32/test_resources.cpp
        winapi/user32/test_painting.cpp
        winapi/user32/test_user_paint.cpp
        winapi/user32/test_user32_ext.cpp
        winapi/user32/test_user32_ext_pointer_input.cpp
        winapi/user32/test_user32_ext_icons_cursors_caret.cpp
        winapi/user32/test_user32_ext_timers_message_time.cpp
        winapi/user32/test_user32_ext_window_queries.cpp
        winapi/user32/test_user32_ext_activation_focus.cpp
        winapi/user32/test_user32_ext_window_pos.cpp
        winapi/user32/test_user32_ext_native_geometry.cpp
        winapi/user32/test_user32_native_resize_host.mm
        winapi/user32/test_nested_host_wait.mm
        winapi/user32/test_user32_ext_monitors_display.cpp
        winapi/user32/test_user32_ext_desktop_station.cpp
        winapi/user32/test_touch_hit_testing.cpp
        winapi/user32/test_user32_ext_system_integration.cpp
        winapi/user32/test_user32_ext_painting_controls.cpp
        winapi/user32/test_s1_windowing.cpp
        winapi/user32/test_cbt_create.cpp
        winapi/user32/test_owner_draw.cpp
        winapi/user32/test_popup_menu.cpp
        winapi/user32/test_session_end.cpp
        winapi/user32/test_ctlcolor_static.cpp
        winapi/user32/test_static_image_layout.cpp
        winapi/user32/test_user32_cpuz.cpp
        winapi/advapi32/test_registry.cpp
        winapi/advapi32/test_registry_enum.cpp
        winapi/advapi32/test_registry_wow64.cpp
        winapi/advapi32/test_security.cpp
        winapi/advapi32/test_security_descriptors.cpp
        winapi/advapi32/test_security_descriptor_parts.cpp
        winapi/advapi32/test_security_tokens.cpp
        winapi/advapi32/test_security_token_restricted.cpp
        winapi/advapi32/test_security_crypt.cpp
        winapi/advapi32/test_security_object_security.cpp
        winapi/advapi32/test_kernel_object_security.cpp
        winapi/advapi32/test_duplicate_handle_access.cpp
        winapi/kernel32/test_bad_pointer.cpp
        winapi/ntdll/test_rtl_create_user_thread.cpp
        winapi/advapi32/test_security_contract.cpp
        winapi/advapi32/test_file_security_contract.cpp
        winapi/advapi32/test_registry_key_security.cpp
        winapi/advapi32/test_security_sddl.cpp
        winapi/advapi32/test_security_s5_tokens.cpp
        winapi/advapi32/test_security_s5_acl.cpp
        winapi/advapi32/test_scm.cpp
        winapi/advapi32/test_m1e_advapi32.cpp
        winapi/advapi32/test_advapi32_cpuz.cpp
        winapi/msvcrt/test_cxx_eh.cpp
        winapi/msvcrt/test_except_handler3.cpp
        winapi/msvcrt/test_crt_init.cpp
        winapi/msvcrt/test_crt_heap_reuse.cpp
        winapi/msvcrt/test_crt_locale.cpp
        winapi/msvcrt/test_crt_environment.cpp
        winapi/msvcrt/test_crt_memory.cpp
        winapi/msvcrt/test_crt_string.cpp
        winapi/msvcrt/test_crt_ucrt_s5.cpp
        winapi/msvcrt/test_crt_ucrt_s6.cpp
        winapi/msvcrt/test_crt_m1a.cpp
        winapi/msvcrt/test_crt_m1b.cpp
        winapi/msvcrt/test_crt_m1c.cpp
        winapi/msvcrt/test_crt_exception_class.cpp
        winapi/msvcrt/test_crt_audit_contracts.cpp
        winapi/msvcrt/test_crt_math.cpp
        winapi/msvcrt/test_crt_stdio.cpp
        winapi/msvcrt/test_crt_stdio_ucrt_abi.cpp
        winapi/msvcrt/test_crt_stdio_buffered_read.cpp
        winapi/msvcrt/test_crt_stdio_stream_open.cpp
        winapi/msvcrt/test_crt_stream_lock.cpp
        winapi/msvcrt/test_crt_stdio_osfhandle.cpp
        winapi/msvcrt/test_crt_stdio_inheritance.cpp
        winapi/msvcrt/test_crt_stdio_blocking.cpp
        winapi/msvcrt/test_crt_stdio_close.cpp
        winapi/msvcrt/test_crt_stdio_std_descriptors.cpp
        winapi/msvcrt/test_crt_stdio_descriptor_limits.cpp
        winapi/msvcrt/test_crt_stdio_binary_reads.cpp
        winapi/msvcrt/test_crt_stdio_fgets_lines.cpp
        winapi/msvcrt/test_crt_printf.cpp
        winapi/msvcrt/test_crt_scanf.cpp
        winapi/msvcrt/test_crt_s6_contracts.cpp
        winapi/msvcrt/test_crt_fenv_mktemp.cpp
        winapi/msvcrt/test_crt_filesystem.cpp
        winapi/msvcrt/test_crt_legacy_exports.cpp
        winapi/msvcrt/test_crt_wine_staples.cpp
        winapi/msvcrt/test_crt_time.cpp
        winapi/msvcrt/test_rtti.cpp
        winapi/gdi32/test_gdi32.cpp
        winapi/gdi32/test_gdi32_cpuz.cpp
        winapi/gdi32/test_gdi32_contracts.cpp
        winapi/gdi32/test_gdi32_text.cpp
        winapi/gdi32/test_gdi32_geometry.cpp
        winapi/gdi32/test_gdi32_arcs_maskblt.cpp
        winapi/gdiplus/test_gdiplus.cpp
        winapi/gdiplus/test_gdiplus_geometry.cpp
        winapi/gdiplus/test_gdiplus_region.cpp
        winapi/gdiplus/test_gdiplus_graphics.cpp
        winapi/gdiplus/test_gdiplus_pen_brush.cpp
        winapi/gdiplus/test_gdiplus_draw.cpp
        winapi/gdiplus/test_gdiplus_text.cpp
        winapi/gdiplus/test_gdiplus_image.cpp
        winapi/gdiplus/test_gdiplus_codec.cpp
        winapi/gdiplus/test_gdiplus_codec_effects.cpp
        winapi/gdiplus/test_gdiplus_codec_metafile.cpp
        winapi/ole32/test_wic_gif.cpp
        winapi/ole32/test_com_core.cpp
        winapi/ole32/test_com_wait_run.cpp
        winapi/ole32/test_com_core_guid_stream.cpp
        winapi/ole32/test_com_core_registration.cpp
        winapi/ole32/test_com_core_activation.cpp
        winapi/ole32/test_com_core_remote_proxy.cpp
        winapi/ole32/test_com_core_marshal_memory.cpp
        winapi/ole32/test_com_shell_link.cpp
        winapi/ole32/test_ole_helper_objects.cpp
        winapi/ole32/test_shell_link_format.cpp
        winapi/ole32/test_com_window_property_store.cpp
        winapi/ole32/test_com_dxdiag_devenum.cpp
        winapi/ole32/test_com_drag_drop_helper.cpp
        winapi/ole32/test_com_filter_mapper.cpp
        winapi/ole32/test_com_wmi.cpp
        winapi/ole32/test_com_network_options.cpp
        winapi/ole32/test_com_file_dialog.cpp
        winapi/ole32/test_com_audio_endpoints.cpp
        winapi/ole32/test_com_filter_graph_interfaces.cpp
        winapi/ole32/test_com_filter_graph_ext.cpp
        winapi/ole32/test_com_dshow_vmr9.cpp
        winapi/ole32/test_com_filter_graph_media.cpp
        winapi/ole32/test_com_filter_graph_events.cpp
        winapi/ole32/test_com_filter_graph_connect.cpp
        winapi/ole32/test_com_wasapi_contract.cpp
        winapi/ole32/test_com_wasapi_services.cpp
        winapi/ole32/test_com_wasapi_sessions.cpp
        winapi/ole32/test_com_wasapi_volume.cpp
        winapi/ole32/test_com_wasapi_capture_devices.cpp
        winapi/ole32/test_com_wasapi_capture_stream.cpp
        winapi/ole32/test_com_audio_engine.cpp
        winapi/ole32/test_com_core_s7_contracts.cpp
        winapi/ole32/test_wic.cpp
        winapi/ole32/test_windowscodecs_dll.cpp
        audio/test_media_player.cpp
        winapi/ole32/test_storage_format.cpp
        winapi/msi/test_msi_engine.cpp
        winapi/msi/test_msi_exports.cpp
        winapi/msi/test_msi_engine_area.cpp
        winapi/sxs/test_sxs.cpp
        winapi/sxs/test_sxs_private_search.cpp
        winapi/msi/test_msi_features.cpp
        winapi/msi/test_msi_files.cpp
        winapi/msi/test_msi_search.cpp
        winapi/msi/test_msi_registration.cpp
        winapi/msi/test_msi_assembly.cpp
        winapi/msi/test_msi_productops.cpp
        winapi/msi/test_msi_customaction.cpp
        winapi/msi/test_msi_remote.cpp
        winapi/msi/test_msi_database.cpp
        winapi/msi/test_msi_ui.cpp
        winapi/oleacc/test_oleacc.cpp
        winapi/oleaut32/test_oleaut32.cpp
        winapi/oleaut32/test_typelib.cpp
        winapi/oleaut32/test_oleaut32_safearray_contract.cpp
        winapi/oleaut32/test_oleaut32_record_exports.cpp
        winapi/oleaut32/test_oleaut32_dispatch.cpp
        winapi/oleaut32/test_ole_picture_codec.cpp
        winapi/combase/test_combase.cpp
        winapi/combase/test_combase_paramiid.cpp
        winapi/rpcrt4/test_rpcrt4.cpp
        winapi/comctl32/test_comctl32.cpp
        winapi/comctl32/test_image_list_stream.cpp
        winapi/comctl32/test_common_control_models.cpp
        winapi/riched20/test_riched20.cpp
        winapi/msftedit/test_msftedit.cpp
        winapi/comdlg32/test_comdlg32.cpp
        winapi/comdlg32/test_comdlg32_dialogs.cpp
        winapi/uxtheme/test_uxtheme.cpp
        winapi/uxtheme/test_uxtheme_oracle.cpp
        winapi/msctf/test_msctf.cpp
        winapi/msctf/test_msctf_tsf.cpp
        winapi/shell32/test_shell_paths.cpp
        winapi/shell32/test_shcore_feature_staging.cpp
        winapi/shell32/test_shell_extract_icon.cpp
        winapi/shell32/test_shell_association.cpp
        winapi/shell32/test_shell_noassoc_oracle.cpp
        winapi/shell32/test_app_user_model_id.cpp
        winapi/shell32/test_shell_known_folders.cpp
        winapi/shell32/test_notify_icons.cpp
        winapi/dbghelp/test_dbghelp.cpp
        winapi/xmllite/test_xmllite_oracle.cpp
        winapi/xmllite/test_xmllite_com.cpp
        winapi/dbghelp/test_dbghelp_file_index.cpp
        winapi/shlwapi/test_shlwapi.cpp
        winapi/shlwapi/test_wine_staples_shlwapi.cpp
        winapi/shlwapi/test_shlwapi_path_extras.cpp
        winapi/shlwapi/test_shlwapi_url.cpp
        winapi/shlwapi/test_shlwapi_str_extras.cpp
        winapi/shlwapi/test_shlwapi_format.cpp
        winapi/propsys/test_propsys.cpp
        winapi/version/test_version.cpp
        winapi/lz32/test_lz32.cpp
        winapi/advpack/test_advpack.cpp
        winapi/wer/test_wer.cpp
        winapi/mpr/test_mpr.cpp
        winapi/mpr/test_mpr_wnet.cpp
        winapi/sensapi/test_sensapi.cpp
        winapi/powrprof/test_powrprof_suspend.cpp
        winapi/dbghelp/test_image_nt_header.cpp
        winapi/imm32/test_imm_escape.cpp
        winapi/advapi32/test_is_text_unicode_set_prov_param.cpp
        winapi/crypt32/test_cert_enum_crls.cpp
        winapi/kernel32/test_wine_staples_kernel32.cpp
        winapi/kernel32/test_wine_staples_payload.cpp
        winapi/kernel32/test_backup_read.cpp
        winapi/kernel32/test_update_resource.cpp
        winapi/kernel32/update_resource_probe_replay.cpp
        winapi/ws2_32/test_ws2_32_async_select.cpp
        winapi/urlmon/test_urlmon.cpp
        winapi/networking/test_net_staples.cpp
        winapi/networking/test_url_download.cpp
        winapi/networking/test_uri_parse.cpp
        winapi/credui/test_credui.cpp
        winapi/credui/test_credui_prompt.cpp
        winapi/cryptui/test_cryptui.cpp
        winapi/esent/test_esent.cpp
        winapi/imagehlp/test_imagehlp.cpp
        winapi/psapi/test_psapi.cpp
        winapi/setupapi/test_setupapi.cpp
        winapi/setupapi/test_setupapi_inf.cpp
        winapi/wtsapi32/test_wtsapi32.cpp
        winapi/wtsapi32/test_wtsapi32_sessions.cpp
        winapi/winsta/test_winsta.cpp
        winapi/ntdll/test_nt_system_process_list.cpp
        winapi/powrprof/test_powrprof.cpp
        winapi/hhctrl/test_hhctrl.cpp
        winapi/oledlg/test_oledlg.cpp
        winapi/ws2_32/test_ws2_32.cpp
        winapi/ws2_32/test_ws2_32_network.cpp
        winapi/ws2_32/test_ws2_32_loopback.cpp
        winapi/ws2_32/test_ws2_32_loopback_sockopt.cpp
        winapi/ws2_32/test_ws2_32_loopback_overlapped.cpp
        winapi/ws2_32/test_ws2_32_loopback_events_connect.cpp
        winapi/ws2_32/test_ws2_32_loopback_events_read.cpp
        winapi/ws2_32/test_ws2_32_loopback_datagram.cpp
        winapi/ws2_32/test_ws2_32_loopback_afd.cpp
        winapi/ws2_32/test_ws2_32_contracts.cpp
        winapi/ws2_32/test_ws2_32_contracts_connection.cpp
        winapi/ws2_32/test_ws2_32_contracts_transfer.cpp
        winapi/ws2_32/test_ws2_32_contracts_options.cpp
        winapi/ws2_32/test_ws2_32_contracts_select.cpp
        winapi/ws2_32/test_ws2_32_contracts_overlapped.cpp
        winapi/ws2_32/test_ws2_32_contracts_resolve.cpp
        winapi/ws2_32/test_ws2_32_contracts_address.cpp
        winapi/ws2_32/test_ws2_32_msg.cpp
        winapi/ws2_32/test_ws2_32_net_record.cpp
        winapi/ws2_32/test_ws2_32_poll.cpp
        winapi/ws2_32/test_ws2_32_addrinfoex.cpp
        winapi/ws2_32/test_ws2_32_datagram_errors.cpp
        winapi/ws2_32/test_ws2_32_datagram_send.cpp
        winapi/ws2_32/test_ws2_32_multicast.cpp
        winapi/wsock32/test_wsock32.cpp
        winapi/mswsock/test_mswsock.cpp
        winapi/netutils/test_netutils.cpp
        winapi/wkscli/test_wkscli.cpp
        winapi/httpapi/test_httpapi.cpp
        winapi/wininet/test_wininet.cpp
        winapi/winhttp/test_winhttp.cpp
        winapi/winhttp/test_winhttp_auth.cpp
        winapi/winhttp/test_http_wire.cpp
        winapi/dnsapi/test_dns_service.cpp
        winapi/wldap32/test_wldap32.cpp
        winapi/crypt32/test_crypt32_thunk_abi.cpp
        winapi/crypt32/test_crypt32_dpapi.cpp
        winapi/crypt32/test_crypt32.cpp
        winapi/crypt32/test_crypt32_bare_digest.cpp
        winapi/crypt32/test_crypt32_system_store.cpp
        winapi/crypt32/test_crypt32_trust_anchors.cpp
        winapi/crypt32/test_crypt32_chain.cpp
        winapi/crypt32/test_crypt32_encoding.cpp
        winapi/crypt32/test_crypt32_pfx.cpp
        winapi/crypt32/test_crypt32_collection_find.cpp
        winapi/crypt32/test_crypt32_context_info.cpp
        winapi/crypt32/test_crypt32_chain_layout.cpp
        winapi/crypt32/test_crypt32_query_object.cpp
        winapi/crypt32/test_crypt32_signer_trio.cpp
        winapi/crypt32/test_crypt32_msg_control.cpp
        winapi/crypt32/test_crypt32_usage_contract.cpp
        winapi/crypt32/test_verify_certificate_signature.cpp
        winapi/crypt32/test_auth_root.cpp
        winapi/crypt32/test_crypt32_revocation.cpp
        winapi/kernel32/test_inbox_components.cpp
        winapi/crypt32/test_crypt32_contracts.cpp
        winapi/crypt32/test_crypt32_wine_staples.cpp
        winapi/crypt32/test_crypt32_cert_functions.cpp
        winapi/crypt32/test_crypt32_encode_signed.cpp
        winapi/crypt32/test_crypt32_issuer_store.cpp
        winapi/crypt32/test_crypt32_string_to_binary.cpp
        winapi/crypt32/test_oid_info.cpp
        winapi/bcrypt/test_bcrypt.cpp
        winapi/bcrypt/test_bcrypt_ecc.cpp
        winapi/bcrypt/bcrypt_ecdh_probe_replay.cpp
        winapi/bcrypt/bcrypt_dh_probe_replay.cpp
        winapi/bcrypt/bcrypt_rsa_probe_replay.cpp
        winapi/bcrypt/test_bcrypt_bignum.cpp
        winapi/mscoree/test_mscoree_shim.cpp
        winapi/servicing/test_cbs_servicing.cpp
        winapi/ntdll/test_rtl_bitmap.cpp
        winapi/ncrypt/test_ncrypt.cpp
        winapi/secur32/test_secur32.cpp
        winapi/sspicli/test_sspicli.cpp
        winapi/userenv/test_profile_environment.cpp
        winapi/authz/test_authz.cpp
        winapi/authz/test_authz_access.cpp
        winapi/ssl/test_ssl_integration.cpp
        winapi/winmm/test_winmm.cpp
        winapi/winmm/test_winmm_mmio.cpp
        winapi/winmm/test_winmm_mci.cpp
        winapi/winmm/test_timer_scheduler.cpp
        winapi/dsound/test_dsound.cpp
        winapi/d2d1/test_d2d1.cpp
        winapi/dwrite/test_dwrite.cpp
        winapi/dwrite/test_dwrite_gdi_interop.cpp
        winapi/dwrite/test_dwrite_rendering.cpp
        winapi/dwrite/test_dwrite_text_analysis.cpp
        winapi/dwrite/test_dwrite_text_layout.cpp
        winapi/dwrite/test_dwrite_font_collection.cpp
        winapi/dwrite/test_dwrite_font_face.cpp
        winapi/dwrite/test_dwrite_gdi_compatible.cpp
        winapi/dwrite/test_dwrite_create_font_face.cpp
        winapi/dwrite/test_dwrite_cleartype.cpp
        winapi/dwrite/test_dwrite_font_matching.cpp
        winapi/dwrite/test_dwrite_font_backend.cpp
        winapi/dwrite/test_dwrite_local_font_file.cpp
        winapi/dwrite/test_dwrite_custom_collection.cpp
        winapi/dwrite/test_dwrite_custom_collection_bench.cpp
        winapi/d3d9/test_d3d9.cpp
        winapi/d3d9/test_d3d9_factory.cpp
        winapi/d3d9/test_d3d9_formats.cpp
        winapi/d3d9/test_d3d9_thunks.cpp
        winapi/d3d9/test_d3d9_device.cpp
        winapi/d3d9/test_d3d9_state.cpp
        winapi/d3d9/test_d3d9_process_vertices.cpp
        winapi/d3d9/test_d3d9_process_vertices_branch.cpp
        winapi/d3d9/test_d3d9_process_vertices_loop.cpp
        winapi/d3d9/test_d3d9_process_vertices_transform.cpp
        winapi/d3d9/test_d3d9_process_vertices_arith.cpp
        winapi/d3d9/test_d3d9_draw_streams.cpp
        winapi/d3d9/test_d3d9_state_block.cpp
        winapi/d3d9/test_d3d9_render_target.cpp
        winapi/d3d9/test_d3d9_fullscreen_cursor.cpp
        winapi/d3d9/test_d3d9_render_target_binding.cpp
        winapi/d3d9/test_d3d9_draw_primitives.cpp
        winapi/d3d9/test_d3d9_fixed_function.cpp
        winapi/d3d9/test_d3d9_fixed_function_state.cpp
        winapi/d3d9/test_d3d9_shaders.cpp
        winapi/d3d9/test_d3d9_swap_chain.cpp
        winapi/d3d9/test_d3d9_ex.cpp
        winapi/d3d9/test_d3d9_present_rects.cpp
        winapi/d3d9/test_d3d9_private_data.cpp
        winapi/d3d9/test_d3d9_buffers.cpp
        winapi/d3d9/test_d3d9_texture_lock.cpp
        winapi/d3d9/test_d3d9_cube_volume_texture.cpp
        winapi/d3d9/test_d3d9_binding_query.cpp
        winapi/d3d9/test_d3d9_in_chain.cpp
        winapi/d3d9/test_d3d9_state_table.cpp
        winapi/d3d9/test_d3d9_surface_transfer.cpp
        winapi/d3d9/test_d3d9_depth_stencil.cpp
        winapi/d3d9/test_d3d9_stretch_rect.cpp
        winapi/d3d9/test_d3d9_palette.cpp
        winapi/d3d11/test_d3d11_binding_rules.cpp
        winapi/d3d11/test_d3d11_buffer_map_and_copy.cpp
        winapi/d3d11/test_d3d11_capsmall.cpp
        winapi/d3d11/test_d3d11_class_linkage.cpp
        winapi/d3d11/test_d3d11_compute_and_blend.cpp
        winapi/d3d11/test_d3d11_cube_views_and_present.cpp
        winapi/d3d11/test_d3d11_present_unlocked_wait.cpp
        winapi/d3d11/test_d3d11_d3d10_device.cpp
        winapi/d3d11/test_d3d11_d3d10_state.cpp
        winapi/d3d11/test_d3d11_dcomp_reentry.cpp
        winapi/d3d11/test_d3d11_deferred_context.cpp
        winapi/d3d11/test_d3d11_depth_only_and_command_lists.cpp
        winapi/d3d11/test_d3d11_device_children.cpp
        winapi/d3d11/test_d3d11_device_creation.cpp
        winapi/d3d11/test_d3d11_device_lock_topology.cpp
        winapi/d3d11/test_d3d11_draw_binding.cpp
        winapi/d3d11/test_d3d11_draw_dump.cpp
        winapi/d3d11/test_d3d11_draw_memo_view_lines.cpp
        winapi/d3d11/test_d3d11_exclusive_fullscreen.cpp
        winapi/d3d11/test_d3d11_extended_sharing.cpp
        winapi/d3d11/test_d3d11_fixed_function.cpp
        winapi/d3d11/test_d3d11_geometry_tessellation.cpp
        winapi/d3d11/test_d3d11_input_layout_creation_rules.cpp
        winapi/d3d11/test_d3d11_live_diag.cpp
        winapi/d3d11/test_d3d11_ms_srv_windows.cpp
        winapi/d3d11/test_d3d11_native_width.cpp
        winapi/d3d11/test_d3d11_optional_caps.cpp
        winapi/d3d11/test_d3d11_predicates_and_buffers.cpp
        winapi/d3d11/test_d3d11_private_data_and_pitches.cpp
        winapi/d3d11/test_d3d11_query.cpp
        winapi/d3d11/test_d3d11_record_refcount.cpp
        winapi/d3d11/test_d3d11_object_table.cpp
        winapi/d3d11/test_device_lock_profile.cpp
        winapi/d3d11/test_d3d11_register_capacity.cpp
        winapi/d3d11/test_d3d11_render_target_views.cpp
        winapi/d3d11/test_d3d11_resource_ops.cpp
        winapi/d3d11/test_d3d11_sharing.cpp
        winapi/d3d11/test_d3d11_state_object_contract.cpp
        winapi/d3d11/test_d3d11_stream_out.cpp
        winapi/d3d11/test_d3d11_surface.cpp
        winapi/d3d11/test_d3d11_swapchain_creation.cpp
        winapi/d3d11/test_d3d11_swapchain_facets.cpp
        winapi/d3d11/test_d3d11_tables.cpp
        winapi/d3d11/test_d3d11_texture_creation.cpp
        winapi/d3d11/test_d3d11_texture_map_and_copy.cpp
        winapi/d3d11/test_d3d11_texture_subresources.cpp
        winapi/d3d11/test_d3d11_tiled.cpp
        winapi/d3d11/test_d3d11_tiled_copy.cpp
        winapi/d3d11/test_d3d11_uav_view_desc.cpp
        winapi/d3d11/test_d3d11_view_contract.cpp
        winapi/d3d11/test_d3d11_volume_and_buffer_views.cpp
        winapi/d3d11/test_d3d11_in_chain.cpp
        winapi/d3d10/test_d3d10.cpp
        winapi/d3d10/test_d3dkmt_oracle.cpp
        winapi/d3d12/test_d3d12.cpp
        winapi/d3d12/test_d3d12_root_signature.cpp
        winapi/d3d12/test_d3d12_layout.cpp
        winapi/d3d12/test_d3d12_caps.cpp
        winapi/d3d12/test_d3d12_stream_out.cpp
        winapi/dxgi/test_dxgi.cpp
        winapi/dxgi/test_dxgi_adapter.cpp
        winapi/dxgi/test_dxgi_adapter_identity.cpp
        winapi/dxgi/test_dxgi_lifetime.cpp
        winapi/dxgi/test_dxgi_output.cpp
        winapi/dxgi/test_dxgi_private_data.cpp
        winapi/dxgi/test_dxgi_video_memory.cpp
        winapi/graphics/test_dwmapi.cpp
        winapi/ui/test_uiautomationcore.cpp
        winapi/graphics/test_opengl32.cpp
        winapi/graphics/test_gl_context_state.cpp
        winapi/graphics/test_gl_pixel_formats.cpp
        winapi/graphics/test_gl_wgl.cpp
        winapi/graphics/test_gl_assembler.cpp
        winapi/graphics/test_gl_texture.cpp
        winapi/graphics/test_gl_pixels.cpp
        winapi/graphics/test_gl_display_list.cpp
        winapi/graphics/test_opengl32_export_audit.cpp
        winapi/graphics/test_d3dkmt_dxcore.cpp
        winapi/graphics/test_glu32.cpp
        winapi/graphics/test_glu32_export_audit.cpp
        winapi/graphics/test_gl_extensions.cpp
        winapi/media/test_mfplat.cpp
        winapi/media/test_mf_oracle_m0.cpp
        winapi/media/test_mf_object_table.cpp
        winapi/media/test_mf_topology.cpp
        winapi/media/test_mf_clock.cpp
        winapi/media/test_mf_sink_driver.cpp
        winapi/media/test_mf_sample_grabber.cpp
        winapi/media/test_mf_audio_renderer.cpp
        winapi/media/test_evr_compose.cpp
        winapi/media/test_evr_sink.cpp
        winapi/media/test_dxva2_manager.cpp
        winapi/media/test_evr_plugins.cpp
        winapi/media/test_mf_topo_loader.cpp
        winapi/media/test_mf_session.cpp
        winapi/media/test_mf_session_sources.cpp
        winapi/media/test_mf_session_custom_sink.cpp
        winapi/media/test_mf_renderer_sessions.cpp
        winapi/media/test_mf_m6_exports.cpp
        winapi/media/test_mf_m6_small_exports.cpp
        winapi/media/test_mf_m6_session_exports.cpp
        winapi/media/test_mf_m6_get_service.cpp
        winapi/media/test_mf_buffers.cpp
        winapi/media/test_mf_2d_buffer.cpp
        winapi/media/test_mf_samples.cpp
        winapi/media/test_mf_work_queues.cpp
        winapi/media/test_mf_events.cpp
        winapi/media/test_mf_m1_gate.cpp
        winapi/media/test_mf_transform_types.cpp
        winapi/media/test_mf_persistent_transforms.cpp
        winapi/media/test_mf_transform_catalogue.cpp
        winapi/media/test_mf_local_transforms.cpp
        winapi/media/test_mf_activate.cpp
        winapi/media/test_mf_plugin_control.cpp
        winapi/media/test_mf_transform_enum.cpp
        winapi/media/test_mf_transform_exports.cpp
        winapi/media/test_mf_dxgi_manager.cpp
        winapi/media/test_mf_dxgi_buffer.cpp
        winapi/media/test_mf_video_sample_allocator.cpp
        winapi/media/test_mf_dxgi_exports.cpp
        winapi/media/test_mft_video_d3d.cpp
        winapi/media/test_mft_driver.cpp
        winapi/media/test_mft_sample_io.cpp
        winapi/media/test_mft_video_types.cpp
        winapi/media/test_mft_video_streaming.cpp
        winapi/media/test_mft_video_controls.cpp
        winapi/media/test_mft_audio.cpp
        winapi/media/test_mft_media_object.cpp
        winapi/media/test_mft_resampler.cpp
        winapi/media/test_mft_color_converter.cpp
        winapi/media/test_mft_video_processor.cpp
        winapi/media/test_mft_video_processor_d3d.cpp
        winapi/media/test_mft_builtin.cpp
        winapi/media/test_mf_m3_gate.cpp
        winapi/media/test_mf_m4_gate.cpp
        winapi/media/test_mf_m4_gate_d3d11.cpp
        winapi/media/test_mf_m4_replay.cpp
        winapi/media/bench_mft_decode.cpp
        winapi/media/test_mf_m2_replay.cpp
        winapi/media/test_mf_m2_gate.cpp
        winapi/media/test_mf_core_exports.cpp
        winapi/media/test_mf_descriptors.cpp
        winapi/media/test_mf_media_type_helpers.cpp
        winapi/media/test_mf_buffer_from_type.cpp
        winapi/media/test_mf_byte_stream.cpp
        winapi/media/test_mf_byte_source.cpp
        winapi/media/test_mf_media_source.cpp
        winapi/media/test_mf_source_resolver.cpp
        winapi/media/test_mf_reader_sync.cpp
        winapi/media/test_mf_reader_async.cpp
        winapi/media/test_mf_reader_exports.cpp
        winapi/media/test_mf_reader_custom_source.cpp
        winapi/media/test_mf_reader_d3d.cpp
        winapi/media/test_mf_reader_guest_source.cpp
        winapi/media/test_mf_reader_more.cpp
        winapi/media/test_mf_reader_chain.cpp
        winapi/media/test_mf_m5_gate.cpp
        winapi/media/test_mf_m6_gate.cpp
        winapi/media/test_mf_m7_modules.cpp
        winapi/media/test_mf_m7_wiring.cpp
        winapi/media/test_mf_m7_platform.cpp
        winapi/media/test_mf_m7_capsule.cpp
        winapi/media/test_mf_m7_inventory.cpp
        winapi/media/test_mf_m7_media_properties.cpp
        winapi/media/test_mf_m7_d3d11_caps.cpp
        winapi/media/test_mf_m7_routes.cpp
        winapi/media/test_mf_m7_movie_player.cpp
        winapi/media/test_mf_m5_replay.cpp
        winapi/media/test_mf_m6_replay.cpp
        winapi/media/test_mf_m6_rate_components.cpp
        winapi/media/test_mfplay.cpp
        winapi/media/test_msvfw32.cpp
        winapi/media/test_avifil32.cpp
        winapi/media/test_inproc_servers.cpp
        media/mf_test_media.mm
        media/mpeg_audio_frames.cpp
        media/iso_bmff_writer.cpp
        media/mf_test_containers.mm
        media/test_mf_test_media.mm
        media/test_isobmff_demux.cpp
        media/test_audio_demux.cpp
        media/alloc_watch.cpp
        media/test_media_codec.cpp
        media/test_h264_dpb.cpp
        media/test_vt_video_decoder.mm
        media/test_vt_surface.mm
        media/test_at_audio_decoder.cpp
        media/test_at_pcm_converter.cpp
        media/test_pixel_convert.cpp
        winapi/ddraw/test_ddraw.cpp
        winapi/vulkan/test_vulkan.cpp
        winapi/vulkan/vulkan_test_view.mm
        winapi/vulkan/test_vulkan_layers.cpp
        winapi/dinput8/test_dinput8.cpp
        winapi/xinput/test_xinput.cpp
    DEPS
        vitreo_winapi
        vitreo_media
        vitreo_windowing
        vitreo_graphics_core
        vitreo_graphics_shader
        vitreo_pe_loader
        vitreo_memory
        # vitreo_winapi's thread-suspend path reports the JIT flag-op histogram
        # at teardown, so objects that pull it in need the JIT library too.
        vitreo_cpu_jit
        # The critical-section guest stress tests call the runtime's block decoder.
        vitreo_execution_runtime
    FRAMEWORKS CoreFoundation CFNetwork Security Foundation VideoToolbox CoreMedia CoreVideo AudioToolbox IOSurface
        AVFoundation
)
# Test media (tests/media): encoded at test time with VideoToolbox /
# AudioToolbox; ARC for the Objective-C++ sources.
set_source_files_properties(
    media/mf_test_media.mm media/test_mf_test_media.mm media/mf_test_media_dump.mm media/mf_test_containers.mm
    media/test_vt_video_decoder.mm media/test_vt_surface.mm
    PROPERTIES COMPILE_OPTIONS -fobjc-arc)
# Writes the manifest for the winoracle probes (run_mf_m3_probes.sh).
add_executable(vitreo_mf_test_media_dump EXCLUDE_FROM_ALL
    media/mf_test_media_dump.mm media/mf_test_media.mm media/mpeg_audio_frames.cpp
    media/iso_bmff_writer.cpp media/mf_test_containers.mm)
target_include_directories(vitreo_mf_test_media_dump PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(vitreo_mf_test_media_dump PRIVATE
    "-framework Foundation" "-framework VideoToolbox" "-framework CoreMedia"
    "-framework CoreVideo" "-framework AudioToolbox" "-framework AVFoundation")
# test_oleaut32_record_exports.cpp replays tools/oracle_probe/oleaut32_ordinals_probe.expected.
set_source_files_properties(winapi/oleaut32/test_oleaut32_record_exports.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_combase_paramiid.cpp reads tools/oracle_probe/roparamiid/roparamiid_probe.expected.
set_source_files_properties(winapi/combase/test_combase_paramiid.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_rtl_bitmap.cpp replays tools/oracle_probe/rtl_bitmap/rtl_bitmap_probe{32,64}.expected.
set_source_files_properties(winapi/ntdll/test_rtl_bitmap.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_cbs_servicing.cpp reads tests/oracle_data/netfx48_winoracle.expected.
set_source_files_properties(winapi/servicing/test_cbs_servicing.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_oid_info.cpp replays tests/oracle_data/crypt_oid_info_probe{32,64}.expected.
set_source_files_properties(winapi/crypt32/test_oid_info.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_nls_locale.cpp replays tools/oracle_probe/nls_*.expected and reads
# tools/nls/cldr_windows_differences.txt.
set_source_files_properties(winapi/kernel32/test_nls_locale.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_nls_sort.cpp replays tools/oracle_probe/nls_sort_probe*.expected and reads
# tools/nls/sort_windows_differences.txt.
set_source_files_properties(winapi/kernel32/test_nls_sort.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_shell_noassoc_oracle.cpp replays tools/oracle_probe/shell_noassoc_probe*.expected.
set_source_files_properties(winapi/shell32/test_shell_noassoc_oracle.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_nc_hit_test.cpp replays the winoracle WM_NCHITTEST sweep (tests/oracle_data).
set_source_files_properties(winapi/user32/test_nc_hit_test.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_input_contracts.cpp replays the winoracle GetKeyNameText rows (tests/oracle_data).
set_source_files_properties(winapi/user32/test_input_contracts.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_set_cursor.cpp replays the winoracle WM_SETCURSOR rows (tests/oracle_data).
set_source_files_properties(winapi/user32/test_set_cursor.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_button_focus.cpp replays the winoracle radio focus rows (tests/oracle_data).
set_source_files_properties(winapi/user32/test_button_focus.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_msftedit.cpp reads the genuine export tables and the winoracle
# expectations (tools/oracle_probe, tests/oracle_data).
set_source_files_properties(winapi/msftedit/test_msftedit.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_shell_extract_icon.cpp reads the .ico fixture under tools/oracle_probe.
set_source_files_properties(winapi/shell32/test_shell_extract_icon.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_volume_names.cpp replays the Windows buffer and error rows.
set_source_files_properties(winapi/kernel32/test_volume_names.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_nt_create_file_oa.cpp replays tools/oracle_probe/nt_create_file_oa_probe{32,64}.expected.
set_source_files_properties(
    winapi/ntdll/test_nt_create_file_oa.cpp
    winapi/ntdll/test_nt_create_section_oa.cpp
    PROPERTIES COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_mf_oracle_m0.cpp also checks the (locally excluded) probe sources in
# tools/oracle_probe when they are present.
set_source_files_properties(winapi/media/test_mf_oracle_m0.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_mf_m3_gate.cpp scans src/ for production callers of register_builtin_decoders.
set_source_files_properties(winapi/media/test_mf_m3_gate.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_mf_m4_gate.cpp scans src/ for production callers of create_mfplat_dxgi_exports.
set_source_files_properties(winapi/media/test_mf_m4_gate.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_mf_m5_gate.cpp scans src/ for production callers of the staged M5 entry points.
set_source_files_properties(winapi/media/test_mf_m5_gate.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_media_foundation_registration.cpp scans src/ for the removed per-process opt-in.
set_source_files_properties(cli/test_media_foundation_registration.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_mf_m7_wiring.cpp reads the production assembly and bring-up sources.
set_source_files_properties(winapi/media/test_mf_m7_wiring.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_mf_m6_gate.cpp scans src/ for production callers of the staged M6 entry points.
set_source_files_properties(winapi/media/test_mf_m6_gate.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_avifil32.cpp replays tools/oracle_probe/avifil32_probe{32,64}.expected
# and builds the probe's fixture files from avifil32_fixtures.h.
set_source_files_properties(winapi/media/test_avifil32.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_bcrypt_ecc.cpp runs winapi/bcrypt/oracle/bcrypt_ecdh_probe.c,
# bcrypt_dh_probe.c and bcrypt_rsa_probe.c in-process
# (bcrypt_ecdh_probe_replay.cpp: the probe source compiled against
# probe_shim/ with Windows' 2-byte wchar_t) and diffs it with the probe's
# Windows .expected files in tests/oracle_data.
set_source_files_properties(winapi/bcrypt/bcrypt_ecdh_probe_replay.cpp winapi/bcrypt/bcrypt_dh_probe_replay.cpp
    winapi/bcrypt/bcrypt_rsa_probe_replay.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/winapi/bcrypt/probe_shim"
    COMPILE_OPTIONS "-fshort-wchar;-w")
# update_resource_probe_replay.cpp compiles the probe program
# update_resource_probe.c against update_resource_shim/ (Windows' 2-byte
# wchar_t); test_update_resource.cpp diffs its transcript with Windows'.
# -O0: the C probe compiled as C++ has constructs the optimizer treats as
# undefined behaviour and turns into a trap.
set_source_files_properties(winapi/kernel32/update_resource_probe_replay.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/winapi/kernel32/update_resource_shim"
    COMPILE_OPTIONS "-fshort-wchar;-w;-O0")
# test_net_staples.cpp / test_url_download.cpp replay
# tests/oracle_data/{net_staples,urlmon_download}_probe*.expected.
set_source_files_properties(winapi/networking/test_net_staples.cpp
    winapi/networking/test_url_download.cpp winapi/networking/test_uri_parse.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_wldap32.cpp replays tools/oracle_probe/wldap32_contract_probe.*.expected.
set_source_files_properties(winapi/wldap32/test_wldap32.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# Oracle-probe expected files (Windows' own output) that WinAPI tests replay.
target_compile_definitions(vitreo_winapi_tests PRIVATE
    VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data")
# GDI raster on Accelerate/vImage
target_sources(vitreo_winapi_tests PRIVATE
    winapi/gdi32/test_gdi_vimage_kernels.cpp
    winapi/gdi32/test_gdi_vimage_blit.cpp
    winapi/gdi32/test_gdi_vimage_bench.cpp)

# ------------------------------------------------------------------------------
# Level 4: runtime integration -- intentionally links the assembled runtime
# ------------------------------------------------------------------------------

# Native controller gesture ownership and connection-observer lifetime.
vitreo_add_test(NAME vitreo_gamepad_host_tests
    SOURCES hardware/test_gamepad_system_gestures.mm
    DEPS vitreo_hardware)

vitreo_add_test(NAME vitreo_platform_tests
    SOURCES
        platform/test_elevation_authorization.cpp
        platform/test_guest_app_bundle.cpp
        platform/test_metal_cache_upkeep.cpp
        platform/test_host_bulk_mapping.cpp
        platform/test_host_computer_name.cpp
        platform/test_host_user_name.cpp
        platform/test_host_hardware.cpp
        platform/test_host_volume_space.cpp
        platform/test_large_stack.cpp
        platform/test_process_sockets.cpp
        platform/test_scoped_environment.cpp
        platform/test_tcc_responsibility.cpp
    DEPS
        vitreo_platform
)
# VITREO_SCOPED_ENV: a process that latches a knob at static initialisation,
# the way the runtime's ~290 environment knobs do, and gives the variable its
# chances at the process. test_scoped_environment.cpp spawns it.
add_executable(vitreo_scoped_environment_probe
    platform/scoped_environment_probe.cpp)
target_link_libraries(vitreo_scoped_environment_probe PRIVATE vitreo_platform)
target_include_directories(vitreo_scoped_environment_probe PRIVATE
    ${CMAKE_SOURCE_DIR}/src)
add_dependencies(vitreo_platform_tests vitreo_scoped_environment_probe)
target_compile_definitions(vitreo_platform_tests PRIVATE
    VITREO_SCOPED_ENV_PROBE_PATH="$<TARGET_FILE:vitreo_scoped_environment_probe>")
# The runtime's embedded Info.plist, linked the same way as into vitreo, so
# the test reads it through the path TCC uses.
target_link_options(vitreo_platform_tests PRIVATE
    "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_SOURCE_DIR}/src/app/macos/vitreo-runtime-Info.plist")
set_property(TARGET vitreo_platform_tests APPEND PROPERTY LINK_DEPENDS
    ${CMAKE_SOURCE_DIR}/src/app/macos/vitreo-runtime-Info.plist)

vitreo_add_test(NAME vitreo_integration_tests
    SOURCES
        cli/test_cli.cpp
        cli/test_cli_callback_policy.cpp
        cli/test_cli_callback_exceptions.cpp
        cli/test_seh32_dispatch_contract.cpp
        cli/test_seh32_callback_boundary.cpp
        cli/test_cxx_eh32_personality.cpp
        cli/test_seh_callback_unwind_rows.cpp
        cli/test_cli_thunk_stack.cpp
        cli/test_cli_sysenter_int2e.cpp
        cli/test_cli_fast_thunk_cache.cpp
        cli/test_direct_thunk.cpp
        cli/test_inchain_thunk.cpp
        cli/test_inchain_kernel32.cpp
        cli/test_inchain_vulkan.cpp
        cli/test_inchain_d3d12.cpp
        cli/test_crossing_cost.cpp
        cli/test_crossing_thread.cpp
        cli/test_opengl32_registration.cpp
        cli/test_media_foundation_registration.cpp
        cli/test_synthetic_module_images.cpp
        cli/test_capsule.cpp
        cli/test_process_command.cpp
        cli/test_config.cpp
        cli/test_run.cpp
        cli/test_main_image_tls.cpp
        cli/test_external_app_mapping.cpp
        cli/test_guest_command_line.cpp
    DEPS
        vitreo_cli
        vitreo_pe_loader
        vitreo_windowing
        vitreo_capsule_env
    FRAMEWORKS CoreFoundation CFNetwork Security
)
# The direct COM crossing's last-error test replays Windows' measured output.
target_compile_definitions(vitreo_integration_tests PRIVATE
    VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data")

# L3 (in-chain API thunk calls) on the JIT tiers that carry guest flags live
# in host NZCV across a block boundary: Tier 0's fused CMP+Jcc legs, x86
# JMP rel32 tails and block-cap fallthroughs reach the in-chain stub with
# NZCV live, and the stub's restore of it matters there. The IR
# backend and traces settle most of those flags first, so with them on a
# broken restore can stay green; each tier gets its own process (the gates
# are read once).
set(VITREO_INCHAIN_SUITE "InChainThunkTest.*:ServeInChainTest.*:InChainKernel32*")
add_test(NAME vitreo_integration_inchain_ir_off
    COMMAND $<TARGET_FILE:vitreo_integration_tests>
            --gtest_filter=${VITREO_INCHAIN_SUITE})
set_tests_properties(vitreo_integration_inchain_ir_off PROPERTIES
    ENVIRONMENT "VITREO_JIT_IR=0")
add_test(NAME vitreo_integration_inchain_traces_off
    COMMAND $<TARGET_FILE:vitreo_integration_tests>
            --gtest_filter=${VITREO_INCHAIN_SUITE})
set_tests_properties(vitreo_integration_inchain_traces_off PROPERTIES
    ENVIRONMENT "VITREO_JIT_TRACES=0;VITREO_JIT_TRACES64=0")
add_test(NAME vitreo_integration_inchain_tier0
    COMMAND $<TARGET_FILE:vitreo_integration_tests>
            --gtest_filter=${VITREO_INCHAIN_SUITE})
set_tests_properties(vitreo_integration_inchain_tier0 PROPERTIES
    ENVIRONMENT "VITREO_JIT_IR=0;VITREO_JIT_TRACES=0;VITREO_JIT_TRACES64=0")

# Every guest->host crossing drains its host call's autorelease pool (MRC
# Objective-C++: the test sends -autorelease itself).
if(APPLE)
    vitreo_add_test(NAME vitreo_thunk_autorelease_tests
        SOURCES
            cli/test_thunk_autorelease.mm
        DEPS
            vitreo_cli
            vitreo_pe_loader
            vitreo_windowing
            vitreo_capsule_env
        FRAMEWORKS Foundation CoreFoundation CFNetwork Security
    )
endif()

# ------------------------------------------------------------------------------
# x86 Oracle Runner (macOS Apple Silicon only, requires the host x86 runner)
# ------------------------------------------------------------------------------
# Builds a small x86_64 helper binary that executes raw x86 instruction bytes on
# the real CPU via the host x86 runner and returns the resulting register/XMM state. Used
# by the oracle-based contract tests to validate interpreter + JIT correctness.

if(APPLE AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "arm64")
    set(ORACLE_RUNNER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/oracle/x86_oracle_runner.c)
    set(ORACLE_RUNNER_BIN ${CMAKE_CURRENT_BINARY_DIR}/x86_oracle_runner)

    add_custom_command(
        OUTPUT ${ORACLE_RUNNER_BIN}
        COMMAND xcrun -sdk macosx clang -arch x86_64 -O2 -Wall -Wextra
                -Wl,-pagezero_size,0x1000
                -o ${ORACLE_RUNNER_BIN} ${ORACLE_RUNNER_SRC}
        COMMAND codesign -s - --force ${ORACLE_RUNNER_BIN}
        DEPENDS ${ORACLE_RUNNER_SRC}
                ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle_bench_protocol.h
        COMMENT "Building the x86 oracle runner at ${ORACLE_RUNNER_BIN}"
        VERBATIM
    )
    add_custom_target(vitreo_x86_oracle_runner ALL DEPENDS ${ORACLE_RUNNER_BIN})

    vitreo_add_test(NAME vitreo_oracle_tests
        SOURCES
            oracle/oracle_client.cpp
            oracle/oracle_contract.cpp
            oracle/test_oracle_runner.cpp
            oracle/test_oracle_contract.cpp
            oracle/test_oracle_contract_64.cpp
            oracle/test_oracle_integer.cpp
            oracle/test_oracle_integer_64.cpp
            oracle/test_oracle_adx_64.cpp
            oracle/test_oracle_bmi_64.cpp
            oracle/test_oracle_fma_all_64.cpp
            oracle/test_oracle_avx_perm_sweep_64.cpp
            oracle/test_oracle_cmpxchg_64.cpp
            oracle/test_oracle_avx_64.cpp
            oracle/test_oracle_avx2_64.cpp
            oracle/test_oracle_avx_permute_gather_64.cpp
            oracle/test_oracle_sse_more_x64.cpp
            oracle/test_oracle_crypto_64.cpp
            oracle/test_oracle_sse_more.cpp
            oracle/test_oracle_sse_more_64.cpp
            oracle/test_oracle_x87.cpp
            oracle/test_oracle_x87_64.cpp
            oracle/test_oracle_fp_rounding_64.cpp
            oracle/test_oracle_mmx.cpp
            oracle/test_oracle_mmx_more.cpp
            oracle/test_oracle_bcd.cpp
            oracle/test_oracle_misc_64.cpp
            oracle/test_oracle_fma_64.cpp
            oracle/test_oracle_bench.cpp
            oracle/cpu_perf_oracle.cpp
            oracle/cpu_perf_catalog.cpp
            oracle/cpu_perf_windows.cpp
            oracle/test_cpu_perf_oracle.cpp
        DEPS
            vitreo_cpu_state
            vitreo_cpu_decode
            vitreo_cpu_interpreter
            vitreo_cpu_jit
            vitreo_cpu_seh
            vitreo_memory
        COMPILE_DEFINITIONS
            VITREO_ORACLE_RUNNER_PATH="${ORACLE_RUNNER_BIN}"
    )
    add_dependencies(vitreo_oracle_tests vitreo_x86_oracle_runner)

    if(NOT VITREO_SSH_EXE)
        find_program(VITREO_SSH_EXE ssh)
        if(NOT VITREO_SSH_EXE)
            set(VITREO_SSH_EXE "ssh")
        endif()
    endif()
    if(NOT VITREO_SCP_EXE)
        find_program(VITREO_SCP_EXE scp)
        if(NOT VITREO_SCP_EXE)
            set(VITREO_SCP_EXE "scp")
        endif()
    endif()
    set(_cpu_perf_win_runner "")
    if(VITREO_MINGW_CC)
        set(_cpu_perf_win_runner
            ${CMAKE_CURRENT_BINARY_DIR}/cpu_perf_windows_runner_x86.exe)
        add_custom_command(
            OUTPUT ${_cpu_perf_win_runner}
            COMMAND ${VITREO_MINGW_CC} -O2 -Wall -Wextra
                    -I${CMAKE_CURRENT_SOURCE_DIR}/oracle
                    -o ${_cpu_perf_win_runner}
                    ${CMAKE_CURRENT_SOURCE_DIR}/oracle/cpu_perf_windows_runner.c
                    -lkernel32
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/oracle/cpu_perf_windows_runner.c
                    ${CMAKE_CURRENT_SOURCE_DIR}/oracle/cpu_perf_windows_protocol.h
            COMMENT "Building CPU perf Windows runner (x86)"
            VERBATIM
        )
        add_custom_target(vitreo_cpu_perf_windows_runner
            DEPENDS ${_cpu_perf_win_runner})
        add_dependencies(vitreo_oracle_tests vitreo_cpu_perf_windows_runner)
    else()
        message(STATUS
            "i686-w64-mingw32-gcc not found: CPU perf Windows column will skip")
    endif()

    set(_cpu_perf_win64_runner "")
    if(VITREO_MINGW64_CC)
        set(_cpu_perf_win64_runner
            ${CMAKE_CURRENT_BINARY_DIR}/cpu_perf_windows_runner_x64.exe)
        add_custom_command(
            OUTPUT ${_cpu_perf_win64_runner}
            COMMAND ${VITREO_MINGW64_CC} -O2 -Wall -Wextra
                    -I${CMAKE_CURRENT_SOURCE_DIR}/oracle
                    -o ${_cpu_perf_win64_runner}
                    ${CMAKE_CURRENT_SOURCE_DIR}/oracle/cpu_perf_windows_runner_x64.c
                    -lkernel32
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/oracle/cpu_perf_windows_runner_x64.c
                    ${CMAKE_CURRENT_SOURCE_DIR}/oracle/cpu_perf_windows_protocol.h
            COMMENT "Building CPU perf Windows runner (x64)"
            VERBATIM
        )
        add_custom_target(vitreo_cpu_perf_windows_runner_x64
            DEPENDS ${_cpu_perf_win64_runner})
        add_dependencies(vitreo_oracle_tests
            vitreo_cpu_perf_windows_runner_x64)
    else()
        message(STATUS
            "x86_64-w64-mingw32-gcc not found: x64 CPU perf Windows column will skip")
    endif()

    target_compile_definitions(vitreo_oracle_tests PRIVATE
        VITREO_CPU_PERF_WIN_RUNNER="${_cpu_perf_win_runner}"
        VITREO_CPU_PERF_WIN64_RUNNER="${_cpu_perf_win64_runner}"
        VITREO_ORACLE_SSH_EXE="${VITREO_SSH_EXE}"
        VITREO_ORACLE_SCP_EXE="${VITREO_SCP_EXE}"
        VITREO_ORACLE_WINDOWS_HOST="${VITREO_WINDOWS_ORACLE_HOST}"
    )
endif()

if(VITREO_ENABLE_WIN_ORACLE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle/win_oracle_client.cpp")
    vitreo_add_test(NAME vitreo_win_oracle_tests
        SOURCES
            winapi_oracle/win_oracle_client.cpp
            winapi_oracle/test_win_oracle_smoke.cpp
        DEPS vitreo_core
        COMPILE_OPTIONS -I${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle
    )

    # The remaining oracle harnesses are standalone tools, not GTest binaries:
    # they drive a Windows VM and print diffs. They deliberately link the whole
    # runtime, because comparing Vitreo against Windows requires all of it.
    set(_win_oracle_runtime_deps
        vitreo_cli
        vitreo_pe_loader
        vitreo_windowing
        vitreo_capsule_env
    )

    # Standalone smoke harness: proves the SSH transport + protocol without
    # dragging in the rest of the test suite.
    add_executable(win_oracle_smoke
        winapi_oracle/win_oracle_client.cpp
        winapi_oracle/win_oracle_smoke_main.cpp
    )
    target_include_directories(win_oracle_smoke PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle
    )

    # Standalone pctrace driver: runs a bounded instruction trace on the
    # Windows VM and dumps it in the same text format as Vitreo's PCTRACE so
    # the two streams can be diffed directly. See win_oracle_pctrace_main.cpp.
    add_executable(win_oracle_pctrace
        winapi_oracle/win_oracle_client.cpp
        winapi_oracle/win_oracle_pctrace_main.cpp
    )
    target_include_directories(win_oracle_pctrace PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle
    )

    # Standalone contract diff harness: runs each annotated export through
    # both the oracle and Vitreo's registered handler, diffs the observable
    # state field-by-field.
    #
    # Generated tests come from tools/winapi_oracle/codegen.py reading
    # tests/winapi_oracle/annotations.py. Regenerated at configure time and
    # whenever annotations.py / codegen.py change.
    set(WIN_ORACLE_GENERATED_CPP
        ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle/generated_tests.cpp)
    add_custom_command(
        OUTPUT  ${WIN_ORACLE_GENERATED_CPP}
        COMMAND ${CMAKE_COMMAND} -E env
                python3 ${CMAKE_SOURCE_DIR}/tools/winapi_oracle/codegen.py
        DEPENDS ${CMAKE_SOURCE_DIR}/tools/winapi_oracle/codegen.py
                ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle/annotations.py
                ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle/annotations_auto.py
        COMMENT "Regenerating win_oracle_diff annotated tests"
        VERBATIM)
    add_executable(win_oracle_diff
        winapi_oracle/win_oracle_client.cpp
        winapi_oracle/win_oracle_diff_main.cpp
        ${WIN_ORACLE_GENERATED_CPP}
    )
    target_include_directories(win_oracle_diff PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle
        ${CMAKE_SOURCE_DIR}/src
    )
    target_link_libraries(win_oracle_diff PRIVATE ${_win_oracle_runtime_deps})

    # Companion tool: dumps every Vitreo-registered thunk so the
    # auto-annotator can decide which APIs to test.
    add_executable(dump_thunks
        winapi_oracle/win_oracle_client.cpp
        winapi_oracle/dump_thunks_main.cpp
    )
    target_include_directories(dump_thunks PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/winapi_oracle
        ${CMAKE_SOURCE_DIR}/src
    )
    target_link_libraries(dump_thunks PRIVATE ${_win_oracle_runtime_deps})

    if(APPLE)
        foreach(_tgt win_oracle_smoke win_oracle_pctrace win_oracle_diff dump_thunks)
            target_link_libraries(${_tgt} PRIVATE
                "-framework CoreFoundation"
                "-framework CFNetwork"
                "-framework Security"
            )
        endforeach()
    endif()
endif()

# ------------------------------------------------------------------------------
# dump_slots -- every thunk slab slot of a guest's registry, in address order
# ------------------------------------------------------------------------------
# The gate for changes to how exports are registered (tests/tools/
# dump_slots_main.cpp): its output must be byte-identical, x86 and --64,
# before and after. A tool, not a test; built with the tests so the gate needs
# no oracle checkout. It links what dump_thunks links (the whole runtime: it
# runs register_all_dlls).
add_executable(dump_slots tools/dump_slots_main.cpp)
target_include_directories(dump_slots PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(dump_slots PRIVATE
    vitreo_cli
    vitreo_pe_loader
    vitreo_windowing
    vitreo_capsule_env
)
if(APPLE)
    target_link_libraries(dump_slots PRIVATE
        "-framework CoreFoundation"
        "-framework CFNetwork"
        "-framework Security"
    )
endif()

# ------------------------------------------------------------------------------
# ISA matrix -- per-form JIT coverage scoreboard
# ------------------------------------------------------------------------------
# `tools/isa_audit.py` scores a mnemonic as
# "lowered" when any one of its operand forms has a `case Opcode::` arm, and
# counts a `BLR` into jit_sse_op as a native lowering. This target measures the
# real thing: it inverts the decoder to enumerate every reachable form, then
# compiles each one and reads back whether the JIT emitted ARM64, called a C++
# semantic helper, or delegated to the interpreter.
if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    set(_isa_matrix_lib_sources
        isa_matrix/isa_form_enum.cpp
        isa_matrix/isa_matrix_probe.cpp)

    add_executable(vitreo-isa-matrix
        ${_isa_matrix_lib_sources}
        isa_matrix/isa_matrix_report.cpp)
    target_include_directories(vitreo-isa-matrix PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/isa_matrix)
    target_link_libraries(vitreo-isa-matrix PRIVATE
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory)

    vitreo_add_test(NAME vitreo_isa_matrix_tests
        SOURCES
            ${_isa_matrix_lib_sources}
            isa_matrix/isa_matrix_exec.cpp
            oracle/oracle_client.cpp
            oracle/oracle_contract.cpp
            isa_matrix/test_isa_matrix.cpp
            isa_matrix/test_isa_matrix_exec.cpp
        DEPS
            vitreo_cpu_state
            vitreo_cpu_decode
            vitreo_cpu_interpreter
            vitreo_cpu_jit
            vitreo_cpu_seh
            vitreo_memory
        COMPILE_DEFINITIONS
            VITREO_ISA_MATRIX_BASELINE="${CMAKE_CURRENT_SOURCE_DIR}/isa_matrix/isa_matrix_baseline.json"
            VITREO_ISA_MATRIX_EXEC_BASELINE="${CMAKE_CURRENT_SOURCE_DIR}/isa_matrix/isa_matrix_exec_baseline.json"
            VITREO_ISA_MATRIX_WORDS_BASELINE="${CMAKE_CURRENT_SOURCE_DIR}/isa_matrix/isa_matrix_words_baseline.json"
            VITREO_ORACLE_RUNNER_PATH="${ORACLE_RUNNER_BIN}"
    )
    target_include_directories(vitreo_isa_matrix_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/isa_matrix
        ${CMAKE_CURRENT_SOURCE_DIR})
    add_dependencies(vitreo_isa_matrix_tests vitreo_x86_oracle_runner)
endif()

# Persistent compiled Metal shaders: archive identity, container, runtime,
# routing, and the upper-bound / gate benchmarks (DISABLED_, run explicitly).
if(APPLE)
    vitreo_add_test(NAME vitreo_metal_pipeline_archive_tests
        SOURCES
            graphics/test_metal_pipeline_archive_bench.mm
            graphics/test_metal_pipeline_archive_shader_cache.mm
        DEPS
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
        FRAMEWORKS Metal Foundation
        COMPILE_OPTIONS -fobjc-arc
        COMPILE_DEFINITIONS
            VITREO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
endif()

# Zero-copy D3D11 dynamic and staging buffers on the real Metal device
# (BufferShadow, the ring, the Map contract matrix, the gate bench).
if(APPLE)
    vitreo_add_test(NAME vitreo_d3d11_zero_copy_tests
        SOURCES
            graphics/test_d3d11_map_zero_copy_ring.cpp
            graphics/test_d3d11_map_zero_copy.cpp
            graphics/test_d3d11_map_zero_copy_draw.cpp
            graphics/test_d3d11_map_zero_copy_bench.cpp
        DEPS
            vitreo_winapi
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
        FRAMEWORKS CoreFoundation CFNetwork Security
    )
    target_compile_definitions(vitreo_d3d11_zero_copy_tests PRIVATE
        VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data")
endif()

# JIT loop-idiom recognition (copy / fill / scan / compare loops): matcher,
# trip solver, bulk primitives, and the interpreter/JIT differential.
# LoopIdiomBench.Gate is the microbenchmark; it runs only with
# VITREO_BENCH_WS2=1 on an otherwise idle machine.
vitreo_add_test(NAME vitreo_ws2_loop_idiom_tests
    SOURCES
        cpu/test_jit_loop_idiom_desc.cpp
        cpu/test_jit_loop_idiom_matcher.cpp
        cpu/test_jit_loop_idiom_trip.cpp
        cpu/test_jit_loop_idiom_mem.cpp
        cpu/test_jit_loop_idiom_diff.cpp
        cpu/test_jit_loop_idiom_bench.cpp
    DEPS
        vitreo_cpu_state
        vitreo_cpu_decode
        vitreo_cpu_interpreter
        vitreo_cpu_jit
        vitreo_cpu_seh
        vitreo_memory
)

# --- (host vcruntime140 memory/string exports) -------------------------------
target_sources(vitreo_integration_tests PRIVATE
    winapi/msvcrt/test_vcruntime_interpose_bodies.cpp
    winapi/msvcrt/test_vcruntime_interpose_stub.cpp
    winapi/msvcrt/test_vcruntime_interpose_bench.cpp
)

# Geometry shaders on Metal mesh pipelines. The probe is raw Metal; it decides whether the lever is
# worth building.
if(APPLE)
    # The probe (GsMeshProbe.UpperBound) and the GPU-time gate skip unless
    # VITREO_WS5_PROBE=1 / VITREO_WS5_BENCH=1: a default sweep
    # (ctest -E "[Oo]racle") must not run a benchmark.
    vitreo_add_test(NAME vitreo_gs_mesh_tests
        SOURCES
            graphics/test_gs_mesh_probe.mm
            graphics/test_gs_mesh_emit.cpp
            graphics/test_gs_mesh_backend.mm
        DEPS
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
        FRAMEWORKS Metal Foundation
        COMPILE_OPTIONS -fobjc-arc
    )
endif()
if(APPLE)
    vitreo_add_test(NAME vitreo_d3d11_gs_mesh_metal_tests
        SOURCES
            winapi/d3d11/test_d3d11_gs_mesh_metal.cpp
        DEPS
            vitreo_winapi
            vitreo_windowing
            vitreo_graphics_core
            vitreo_graphics_shader
            vitreo_graphics_metal
            vitreo_pe_loader
            vitreo_memory
            vitreo_cpu_jit
        FRAMEWORKS CoreFoundation CFNetwork Security
    )
endif()
target_sources(vitreo_winapi_tests PRIVATE winapi/d3d11/test_d3d11_gs_mesh_routing.cpp)
vitreo_add_test(NAME vitreo_gs_mesh_select_tests
    SOURCES
        winapi/d3d11/test_d3d11_gs_mesh_select.cpp
        ${CMAKE_SOURCE_DIR}/src/winapi/graphics/d3d11/d3d11_gs_mesh_select.cpp
    DEPS
        vitreo_graphics_core
        vitreo_graphics_shader
)

# Independent Windows RegRenameKey oracle, both guest calling conventions.
vitreo_add_test(NAME vitreo_registry_contract_tests
    SOURCES winapi/advapi32/test_registry.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_reg_rename_contract.py")
    add_test(NAME audit_reg_rename_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_reg_rename_contract.py
            --check ${PROJECT_SOURCE_DIR}/src/winapi/advapi32/registry/reg_rename_contract.inc)
endif()

vitreo_add_test(NAME vitreo_gdi_region_contract_tests
    SOURCES winapi/gdi32/test_get_random_rgn.cpp winapi/gdi32/test_gdi32_geometry.cpp
            windowing/test_window_scene.cpp
            winapi/user32/test_painting.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
    COMPILE_DEFINITIONS VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data"
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_get_random_rgn_contract.py")
    add_test(NAME audit_get_random_rgn_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_get_random_rgn_contract.py --check)
endif()

# Keep the legacy process-launch regression independent of the monolithic suite.
vitreo_add_test(NAME vitreo_winexec_contract_tests
    SOURCES winapi/kernel32/test_winexec.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)

vitreo_add_test(NAME vitreo_startup_message_tests
    SOURCES ipc/test_startup_message.cpp
    DEPS vitreo_ipc
)

vitreo_add_test(NAME vitreo_d3d8_tests
    SOURCES winapi/d3d8/test_d3d8.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)

if(EXISTS "${PROJECT_SOURCE_DIR}/tools/gen_d3d8_contract.py")
    add_test(NAME audit_d3d8_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/gen_d3d8_contract.py)
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_winexec_contract.py")
    add_test(NAME audit_winexec_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_winexec_contract.py --check)
endif()

if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_process_execute_contract.py")
    add_test(NAME audit_process_execute_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_process_execute_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_registry_query_contract_tests
    SOURCES winapi/advapi32/test_registry_query.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_reg_query_contract.py")
    add_test(NAME audit_reg_query_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_reg_query_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_drive_type_contract_tests
    SOURCES winapi/kernel32/test_drive_type.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_drive_type_contract.py")
    add_test(NAME audit_drive_type_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_drive_type_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_registry_open_contract_tests
    SOURCES winapi/advapi32/test_registry_open_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/oracle_probe/reg_open_sdk_generate.py")
    add_test(NAME audit_reg_open_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/oracle_probe/reg_open_sdk_generate.py --check)
endif()

vitreo_add_test(NAME vitreo_ext_text_out_contract_tests
    SOURCES winapi/gdi32/test_ext_text_out_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_ext_text_out_contract.py")
    add_test(NAME audit_ext_text_out_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_ext_text_out_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_create_dibitmap_contract_tests
    SOURCES winapi/gdi32/test_create_dibitmap_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_create_dib_bitmap_contract.py")
    add_test(NAME audit_create_dibitmap_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_create_dib_bitmap_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_palette_contract_tests
    SOURCES winapi/gdi32/test_palette_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_palette_contract.py")
    add_test(NAME audit_palette_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_palette_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_text_extent_output_contract_tests
    SOURCES winapi/gdi32/test_text_extent_output_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_text_extent_output_contract.py")
    add_test(NAME audit_text_extent_output_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_text_extent_output_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_ver_language_contract_tests
    SOURCES winapi/version/test_ver_language_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/oracle_probe/ver_language_generate.py")
    add_test(NAME audit_ver_language_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/oracle_probe/ver_language_generate.py --check)
endif()

vitreo_add_test(NAME vitreo_cursor_confinement_tests
    SOURCES windowing/test_cursor_confinement.cpp
)
target_include_directories(vitreo_cursor_confinement_tests PRIVATE ${CMAKE_SOURCE_DIR}/include)

vitreo_add_test(NAME vitreo_cursor_clip_contract_tests
    NO_DISCOVER
    SOURCES winapi/user32/test_cursor_clip_contract.cpp windowing/test_cursor_warp_deltas.mm
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
add_test(NAME cursor_clip_contract COMMAND vitreo_cursor_clip_contract_tests)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_cursor_clip_contract.py")
    add_test(NAME audit_cursor_clip_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_cursor_clip_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_flush_buffers_contract_tests
    SOURCES winapi/kernel32/test_flush_buffers_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/oracle_probe/flush_buffers_generate.py")
    add_test(NAME audit_flush_buffers_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/oracle_probe/flush_buffers_generate.py --check)
endif()

vitreo_add_test(NAME vitreo_dialog_result_contract_tests
    SOURCES winapi/user32/test_dialog_result_contract.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
if(EXISTS "${PROJECT_SOURCE_DIR}/tools/generate_dialog_result_contract.py")
    add_test(NAME audit_dialog_result_contract
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/generate_dialog_result_contract.py --check)
endif()

vitreo_add_test(NAME vitreo_child_dialog_geometry_tests
    SOURCES winapi/user32/test_child_dialog_geometry.cpp
            winapi/user32/test_dialog_private_class.cpp
            winapi/user32/test_dialog_template_font.cpp
            winapi/user32/test_dialog_keyboard.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)
# test_dialog_keyboard.cpp replays button_cmdlink_keys_probe64.expected.
target_compile_definitions(vitreo_child_dialog_geometry_tests PRIVATE
    VITREO_ORACLE_PROBE_DIR="${CMAKE_SOURCE_DIR}/tests/oracle_data")

vitreo_add_test(NAME vitreo_crt_command_line_contract_tests
    SOURCES winapi/msvcrt/test_crt_init.cpp
    DEPS vitreo_winapi vitreo_windowing vitreo_graphics_core vitreo_graphics_shader
         vitreo_pe_loader vitreo_memory vitreo_cpu_jit vitreo_execution_runtime
)

find_package(Python3 COMPONENTS Interpreter)
find_program(VITREO_MINGW64_GCC x86_64-w64-mingw32-gcc)
find_program(VITREO_MINGW32_GCC i686-w64-mingw32-gcc)
find_program(VITREO_MINGW64_OBJCOPY x86_64-w64-mingw32-objcopy)
find_program(VITREO_MINGW32_OBJCOPY i686-w64-mingw32-objcopy)
if(Python3_Interpreter_FOUND AND VITREO_MINGW64_GCC AND VITREO_MINGW32_GCC
        AND VITREO_MINGW64_OBJCOPY AND VITREO_MINGW32_OBJCOPY)
    add_test(NAME vitreo_rtl_init_unicode_string_guest_code
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/src/winapi/system/ntdll/generate_rtl_init_unicode_string_guest.py --check)
endif()

# The Vulkan frontend's struct offsets, constants and format table are generated
# from the Khronos SDK headers; fail when a generated file no longer matches.
set(VITREO_VULKAN_SDK_INCLUDE "/opt/homebrew/include" CACHE PATH "Khronos Vulkan SDK include root")
if(EXISTS "${VITREO_VULKAN_SDK_INCLUDE}/vulkan/vulkan_core.h")
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME vitreo_vulkan_sdk_command_stdcall
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/generate_vulkan_commands.py
                    ${VITREO_VULKAN_SDK_INCLUDE} --check)
        add_test(NAME vitreo_vulkan_sdk_format_table
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/generate_vulkan_formats.py
                    ${VITREO_VULKAN_SDK_INCLUDE} --check)
        if(VITREO_MINGW64_GCC AND VITREO_MINGW32_GCC)
            add_test(NAME vitreo_vulkan_sdk_instance_layout
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/generate_vulkan_instance_layout.py
                        ${VITREO_VULKAN_SDK_INCLUDE} --check)
            # The loader/layer interface (vk_layer.h layouts, vk.xml command
            # dispatch types and instance extension names).
            add_test(NAME vitreo_vulkan_sdk_layer_tables
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/generate_vulkan_layer_tables.py
                        ${VITREO_VULKAN_SDK_INCLUDE} --check)
        endif()
    endif()
endif()
# test_jit_parity_64_isa_corners.cpp replays the Intel rows of isa_corner_probe.
set_source_files_properties(cpu/test_jit_parity_64_isa_corners.cpp PROPERTIES
    COMPILE_DEFINITIONS VITREO_ISA_CORNER_EXPECTED="${CMAKE_SOURCE_DIR}/tests/oracle_data/isa_corner_probe.x64.expected")
