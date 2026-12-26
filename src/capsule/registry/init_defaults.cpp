// SPDX-License-Identifier: LGPL-2.1-only

/// @file init_defaults.cpp
/// @brief Capsule registry: the keys and values of a fresh hive (REG-001)
///
/// Registry::init_defaults writes the keys and values Windows itself
/// publishes and applications read without creating them: the Windows NT
/// CurrentVersion version values, fonts, DirectX, shell folders, COM class
/// registrations, device and service keys, .NET Framework keys and their
/// WOW6432Node copies.

#include "capsule/registry/registry.hpp"
#include "core/pe/os_version.hpp"
#include "capsule/registry/font_substitutes.hpp"

#include <codecvt>
#include <cwctype>
#include <cstdio>
#include <fstream>
#include <locale>
#include <sstream>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace vitreo::capsule {

// =============================================================================
// init_defaults
// =============================================================================

void Registry::init_defaults() {
    seed_version_defaults();
    seed_msxml_classes();
    seed_script_classes();
    seed_media_classes();
    seed_wmi_classes();
    seed_command_script_classes();
    seed_inbox_document_classes();
    seed_shell_folder_defaults();
    seed_service_and_device_defaults();
    seed_wow64_view_defaults();
    seed_crypto_provider_defaults();

    // HKLM\HARDWARE\DESCRIPTION is published from the host hardware at every
    // process start (winapi::publish_hardware_description); like the rest of
    // HKLM\HARDWARE it is volatile and never saved.
}

/// The Windows NT and Windows CurrentVersion values, FontSubstitutes and DirectX.
void Registry::seed_version_defaults() {
    using namespace std::string_literals;

    // Pre-populate HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion
    auto parts = split_reg_path(L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion");
    RegNode* cv = walk_path(m_hklm.get(), parts, /*create=*/true);
    if (cv) {
        cv->values[L"ProductName"] =
            RegValue{RegType::Sz, {L"Windows 10 Enterprise"s}};
        const std::wstring build = std::to_wstring(pe::kOsBuildNumber);
        cv->values[L"CurrentBuild"] =
            RegValue{RegType::Sz, {build}};
        // Windows publishes both CurrentBuild and CurrentBuildNumber
        // (same string). Version probes query the latter.
        cv->values[L"CurrentBuildNumber"] =
            RegValue{RegType::Sz, {build}};
        cv->values[L"CurrentVersion"] =
            RegValue{RegType::Sz, {L"6.3"s}};
        // Empty service-pack string, so RegQueryValueEx succeeds. A missing
        // CSDVersion is ERROR_FILE_NOT_FOUND, and an installer property bag
        // treats that as a hard failure.
        cv->values[L"CSDVersion"] =
            RegValue{RegType::Sz, {L""s}};
        cv->values[L"CurrentMajorVersionNumber"] =
            RegValue{RegType::Dword, {u32{10}}};
        cv->values[L"CurrentMinorVersionNumber"] =
            RegValue{RegType::Dword, {u32{0}}};
        // UBR, the update build revision (REG_DWORD on every Windows 10/11
        // installation): software that reports or fingerprints the OS reads
        // it beside CurrentBuild. It is the revision the synthetic system
        // modules' version resources carry.
        cv->values[L"UBR"] =
            RegValue{RegType::Dword, {u32{pe::kOsBuildRevision}}};
        // The build lab strings of the release build Vitreo presents
        // (Windows 10 2004, build 19041, "vb_release"). Every installation
        // publishes all three as REG_SZ (perflib_v2_consumer_probe "reg
        // BuildLab*"); DxDiag's szBuildLab and OS description are read from
        // them, and they are identical in both registry views.
        static_assert(pe::kOsBuildNumber == 19041,
                      "the build lab strings name build 19041");
        cv->values[L"BuildBranch"] = RegValue{RegType::Sz, {L"vb_release"s}};
        cv->values[L"BuildLab"] =
            RegValue{RegType::Sz, {L"19041.vb_release.191206-1406"s}};
        cv->values[L"BuildLabEx"] =
            RegValue{RegType::Sz, {L"19041.1.amd64fre.vb_release.191206-1406"s}};
        cv->values[L"ReleaseId"] = RegValue{RegType::Sz, {L"2004"s}};
    }

    // The logical font aliases (Learn, "Using MS Shell Dlg and MS Shell Dlg
    // 2": the mappings are stored in this key). GDI, DirectWrite, and
    // applications that perform their own fallback discovery open it even
    // on a fresh installation. The values are Vitreo's own documented alias
    // set (font_substitutes.hpp), the same one GDI's face mapper applies.
    {
        auto font_parts = split_reg_path(
            L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes");
        RegNode* fonts = walk_path(m_hklm.get(), font_parts, /*create=*/true);
        if (fonts) {
            for (const auto& entry : kFontSubstitutes) {
                fonts->values[std::wstring(entry.alias.begin(), entry.alias.end())] =
                    RegValue{RegType::Sz,
                             {std::wstring(entry.target.begin(), entry.target.end())}};
            }
        }
    }

    // HKLM\SOFTWARE\Microsoft\DirectX: every Windows since XP SP2 records
    // the installed DirectX runtime here as Version "4.09.00.0904" (REG_SZ)
    // and InstalledVersion 00 00 00 09 00 00 00 00 (REG_BINARY), in both
    // registry views (winoracle `reg query`, Windows 11 26200). The DirectX
    // redistributable's dxupdate.dll reads Version before installing and
    // fails the whole setup without it.
    auto dx_parts = split_reg_path(L"SOFTWARE\\Microsoft\\DirectX");
    RegNode* dx = walk_path(m_hklm.get(), dx_parts, /*create=*/true);
    if (dx) {
        dx->values[L"Version"] = RegValue{RegType::Sz, {L"4.09.00.0904"s}};
        dx->values[L"InstalledVersion"] =
            RegValue{RegType::Binary, {std::vector<u8>{0, 0, 0, 9, 0, 0, 0, 0}}};
    }

    // HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion, distinct from the NT
    // key above. Installer property-bag init opens this key.
    // ERROR_FILE_NOT_FOUND here becomes a later procedure exception.
    auto win_cv_parts =
        split_reg_path(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion");
    RegNode* win_cv = walk_path(m_hklm.get(), win_cv_parts, /*create=*/true);
    if (win_cv) {
        win_cv->values[L"ProgramFilesDir"] =
            RegValue{RegType::Sz, {L"C:\\Program Files"s}};
        win_cv->values[L"ProgramFilesDir (x86)"] =
            RegValue{RegType::Sz, {L"C:\\Program Files (x86)"s}};
        win_cv->values[L"CommonFilesDir"] =
            RegValue{RegType::Sz, {L"C:\\Program Files\\Common Files"s}};
        win_cv->values[L"CommonFilesDir (x86)"] =
            RegValue{RegType::Sz,
                     {L"C:\\Program Files (x86)\\Common Files"s}};
        win_cv->values[L"ProgramFilesPath"] =
            RegValue{RegType::ExpandSz, {L"%ProgramFiles%"s}};
        win_cv->values[L"CommonFilesPath"] =
            RegValue{RegType::ExpandSz, {L"%CommonProgramFiles%"s}};
        // 64-bit Windows names the native directories for both views
        // (tests/oracle_data/wow64_registry_seeds.x86.expected).
        win_cv->values[L"ProgramW6432Dir"] =
            RegValue{RegType::Sz, {L"C:\\Program Files"s}};
        win_cv->values[L"CommonW6432Dir"] =
            RegValue{RegType::Sz, {L"C:\\Program Files\\Common Files"s}};
    }

    // The User Account Control policy values with their documented defaults
    // (Learn: "User Account Control settings and configuration", Registry
    // tab). Vitreo models UAC as enabled (elevation requests are granted
    // through the runas path; RtlQueryElevationFlags reports the facility
    // on), so the policy store says so too: the NSIS UAC plug-in falls back
    // to its pre-Vista "Run as" credential dialog when EnableLUA reads 0 or
    // is missing. EnableInstallerDetection is the home-edition default (1),
    // matching the installer-detection heuristic Vitreo applies. REG_DWORD:
    // pending winoracle reg query (Learn states the numbers only).
    if (RegNode* uac = walk_path(
            m_hklm.get(),
            split_reg_path(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System"),
            /*create=*/true)) {
        const std::pair<const wchar_t*, u32> policy[] = {
            {L"FilterAdministratorToken", 0u},   {L"EnableUIADesktopToggle", 0u},
            {L"ConsentPromptBehaviorAdmin", 5u}, {L"ConsentPromptBehaviorUser", 3u},
            {L"EnableInstallerDetection", 1u},   {L"ValidateAdminCodeSignatures", 0u},
            {L"EnableSecureUIAPaths", 1u},       {L"EnableLUA", 1u},
            {L"PromptOnSecureDesktop", 1u},      {L"EnableVirtualization", 1u},
        };
        for (const auto& [name, value] : policy) {
            if (uac->values.find(name) == uac->values.end()) {
                uac->values[name] = RegValue{RegType::Dword, {value}};
            }
        }
    }
}

/// ProgID and CLSID registrations of the MSXML DOM coclasses.
void Registry::seed_msxml_classes() {
    using namespace std::string_literals;

    // Class registrations for the MSXML DOM coclasses. HKEY_CLASSES_ROOT is
    // a merged view over HKLM\Software\Classes and HKCU\Software\Classes,
    // so these must live in the machine class store to be reachable there.
    // ProgID -> CLSID for the MSXML DOM coclasses. MSXML ships with
    // Windows, so these registrations exist on every installation; WiX Burn and
    // other installers resolve them with CLSIDFromProgID(L"Msxml2.DOMDocument")
    // and fail with CO_E_CLASSSTRING when they are absent.
    {
        // Registrations as Windows 11 ships them (HKCR read on winoracle,
        // tests/oracle_data/msxml_dom_registry.expected). Every
        // version-independent and 3.0 coclass lives in msxml3.dll, the 6.0
        // ones in msxml6.dll; 2.6 and 4.0 are not registered at all.
        struct MsxmlProgId {
            const wchar_t* progid;
            const wchar_t* clsid;
            const wchar_t* description;
            const wchar_t* cur_ver;   ///< nullptr when the key has no CurVer
        };
        struct MsxmlClass {
            const wchar_t* clsid;
            const wchar_t* description;
            const wchar_t* progid;
            const wchar_t* version_independent; ///< nullptr when absent
            const wchar_t* server;
        };
        static constexpr wchar_t kDomDocument[]   =
            L"{2933BF90-7B36-11D2-B20E-00C04F983E60}";
        static constexpr wchar_t kFreeThreaded[]  =
            L"{2933BF91-7B36-11D2-B20E-00C04F983E60}";
        static constexpr wchar_t kDomDocument2[]  =
            L"{F6D90F11-9C73-11D3-B32E-00C04F990BB4}";
        static constexpr wchar_t kFreeThreaded2[] =
            L"{F6D90F12-9C73-11D3-B32E-00C04F990BB4}";
        static constexpr wchar_t kDomDocument30[] =
            L"{F5078F32-C551-11D3-89B9-0000F81FE221}";
        static constexpr wchar_t kFreeThreaded30[] =
            L"{F5078F33-C551-11D3-89B9-0000F81FE221}";
        static constexpr wchar_t kDomDocument60[] =
            L"{88D96A05-F192-11D4-A65F-0040963251E5}";
        static constexpr wchar_t kFreeThreaded60[] =
            L"{88D96A06-F192-11D4-A65F-0040963251E5}";
        static constexpr wchar_t kDom[]   = L"XML DOM Document";
        static constexpr wchar_t kFtDom[] = L"Free Threaded XML DOM Document";

        const MsxmlProgId progids[] = {
            {L"Microsoft.XMLDOM", kDomDocument, kDom, L"Microsoft.XMLDOM.1.0"},
            {L"Microsoft.XMLDOM.1.0", kDomDocument, kDom, nullptr},
            {L"Microsoft.FreeThreadedXMLDOM", kFreeThreaded, kFtDom, nullptr},
            {L"Microsoft.FreeThreadedXMLDOM.1.0", kFreeThreaded, kFtDom, nullptr},
            {L"MSXML.DOMDocument", kDomDocument, kDom, L"Microsoft.XMLDOM.1.0"},
            {L"Msxml2.DOMDocument", kDomDocument2, kDom,
             L"Msxml2.DOMDocument.3.0"},
            {L"Msxml2.FreeThreadedDOMDocument", kFreeThreaded2, kFtDom, nullptr},
            {L"Msxml2.DOMDocument.3.0", kDomDocument30,
             L"XML DOM Document 3.0", nullptr},
            {L"Msxml2.FreeThreadedDOMDocument.3.0", kFreeThreaded30,
             L"Free Threaded XML DOM Document 3.0", nullptr},
            {L"Msxml2.DOMDocument.6.0", kDomDocument60,
             L"XML DOM Document 6.0", nullptr},
            {L"Msxml2.FreeThreadedDOMDocument.6.0", kFreeThreaded60,
             L"Free Threaded XML DOM Document 6.0", nullptr},
        };
        const MsxmlClass classes_list[] = {
            {kDomDocument, kDom, L"Microsoft.XMLDOM.1.0", L"Microsoft.XMLDOM",
             L"msxml3.dll"},
            {kFreeThreaded, kFtDom, L"Microsoft.FreeThreadedXMLDOM.1.0",
             L"Microsoft.FreeThreadedXMLDOM", L"msxml3.dll"},
            {kDomDocument2, kDom, L"Msxml2.DOMDocument", L"Msxml2.DOMDocument",
             L"msxml3.dll"},
            {kFreeThreaded2, kFtDom, L"Msxml2.FreeThreadedDOMDocument",
             L"Msxml2.FreeThreadedDOMDocument", L"msxml3.dll"},
            {kDomDocument30, L"XML DOM Document 3.0", L"Msxml2.DOMDocument.3.0",
             L"Msxml2.DOMDocument", L"msxml3.dll"},
            {kFreeThreaded30, L"Free Threaded XML DOM Document 3.0",
             L"Msxml2.FreeThreadedDOMDocument.3.0",
             L"Msxml2.FreeThreadedDOMDocument", L"msxml3.dll"},
            {kDomDocument60, L"XML DOM Document 6.0", L"Msxml2.DOMDocument.6.0",
             nullptr, L"msxml6.dll"},
            {kFreeThreaded60, L"Free Threaded XML DOM Document 6.0",
             L"Msxml2.FreeThreadedDOMDocument.6.0", nullptr, L"msxml6.dll"},
        };

        const std::wstring classes = L"Software\\Classes\\";
        const auto set_default = [&](const std::wstring& path,
                                     const wchar_t* value) {
            RegNode* node = walk_path(m_hklm.get(), split_reg_path(path),
                                      /*create=*/true);
            if (node != nullptr) {
                node->values[L""] = RegValue{RegType::Sz, {std::wstring(value)}};
            }
            return node;
        };
        for (const auto& entry : progids) {
            const std::wstring root = classes + entry.progid;
            (void)set_default(root, entry.description);
            (void)set_default(root + L"\\CLSID", entry.clsid);
            if (entry.cur_ver != nullptr) {
                (void)set_default(root + L"\\CurVer", entry.cur_ver);
            }
        }
        for (const auto& entry : classes_list) {
            const std::wstring root = classes + L"CLSID\\" + entry.clsid;
            (void)set_default(root, entry.description);
            if (RegNode* inproc =
                    set_default(root + L"\\InprocServer32", entry.server)) {
                inproc->values[L"ThreadingModel"] =
                    RegValue{RegType::Sz, {L"Both"s}};
            }
            (void)set_default(root + L"\\ProgID", entry.progid);
            if (entry.version_independent != nullptr) {
                (void)set_default(root + L"\\VersionIndependentProgID",
                                  entry.version_independent);
            }
        }
    }
}

/// The Windows Script engine and runtime classes Windows ships: VBScript
/// (vbscript.dll, its RegExp object) and the Scripting Runtime
/// (scrrun.dll's Dictionary and FileSystemObject). As Windows 11 registers
/// them (HKCR read on winoracle: tests/oracle_data/script_classes_registry
/// .expected). JScript and Scripting.Encoder are not registered: Vitreo
/// implements neither.
void Registry::seed_script_classes() {
    using namespace std::string_literals;
    struct ProgId {
        const wchar_t* progid;
        const wchar_t* description;
        const wchar_t* clsid;
        bool ole_script;  ///< an OLEScript (REG_NONE) subkey
    };
    struct Class {
        const wchar_t* clsid;
        const wchar_t* description;
        const wchar_t* server;
        const wchar_t* threading;
        const wchar_t* progid;
        bool ole_script;
        std::initializer_list<const wchar_t*> categories;
    };
    static constexpr wchar_t kVbscript[] = L"{B54F3741-5B07-11cf-A4B0-00AA004A55E8}";
    static constexpr wchar_t kRegExp[] = L"{3F4DACA4-160D-11D2-A8E9-00104B365C9F}";
    static constexpr wchar_t kDictionary[] = L"{EE09B103-97E0-11CF-978F-00A02463E06F}";
    static constexpr wchar_t kFso[] = L"{0D43FE01-F093-11CF-8940-00A0C9054228}";
    const ProgId progids[] = {
        {L"VBScript", L"VB Script Language", kVbscript, true},
        {L"VBS", L"VB Script Language", kVbscript, true},
        {L"VBScript.RegExp", L"VBScript Regular Expression", kRegExp, true},
        {L"Scripting.Dictionary", L"Scripting.Dictionary", kDictionary, false},
        {L"Scripting.FileSystemObject", L"FileSystem Object", kFso, false},
    };
    const Class classes_list[] = {
        // CATID_ActiveScript, CATID_ActiveScriptParse (activscp.h).
        {kVbscript, L"VB Script Language", L"vbscript.dll", L"Both", L"VBScript", true,
         {L"{F0B7A1A1-9847-11CF-8F20-00805F2CD064}", L"{F0B7A1A2-9847-11CF-8F20-00805F2CD064}"}},
        {kRegExp, L"VBScript Regular Expression", L"vbscript.dll", L"Apartment", L"VBScript.RegExp", true, {}},
        // CATID_SafeForScripting.
        {kDictionary, L"Scripting.Dictionary", L"scrrun.dll", L"Apartment", L"Scripting.Dictionary", false,
         {L"{7DD95801-9882-11CF-9FA9-00AA006C42C4}"}},
        {kFso, L"FileSystem Object", L"scrrun.dll", L"Both", L"Scripting.FileSystemObject", false, {}},
    };
    const std::wstring classes = L"Software\\Classes\\";
    const auto set_default = [&](const std::wstring& path, const wchar_t* value) {
        RegNode* node = walk_path(m_hklm.get(), split_reg_path(path), /*create=*/true);
        if (node != nullptr && value != nullptr) node->values[L""] = RegValue{RegType::Sz, {std::wstring(value)}};
        return node;
    };
    const auto set_none = [&](const std::wstring& path) {
        RegNode* node = walk_path(m_hklm.get(), split_reg_path(path), /*create=*/true);
        if (node != nullptr) node->values[L""] = RegValue{RegType::None, {}};
    };
    for (const ProgId& p : progids) {
        const std::wstring root = classes + p.progid;
        (void)set_default(root, p.description);
        (void)set_default(root + L"\\CLSID", p.clsid);
        if (p.ole_script) set_none(root + L"\\OLEScript");
    }
    for (const Class& c : classes_list) {
        const std::wstring root = classes + L"CLSID\\" + c.clsid;
        (void)set_default(root, c.description);
        if (RegNode* inproc = set_default(root + L"\\InprocServer32", c.server))
            inproc->values[L"ThreadingModel"] = RegValue{RegType::Sz, {std::wstring(c.threading)}};
        (void)set_default(root + L"\\ProgID", c.progid);
        if (c.ole_script) set_none(root + L"\\OLEScript");
        for (const wchar_t* cat : c.categories) set_none(root + L"\\Implemented Categories\\" + cat);
    }
}

/// DirectSound and WIC imaging factory coclasses.
void Registry::seed_media_classes() {
    using namespace std::string_literals;

    // DirectSound coclasses (dsound.h): CoCreateInstance hands out an
    // uninitialized object that IDirectSound8::Initialize,
    // IDirectSoundCapture8::Initialize or IDirectSoundFullDuplex::Initialize
    // binds to a device. dsound.dll's
    // DllGetClassObject serves them.
    {
        struct DsoundClass {
            const wchar_t* clsid;
            const wchar_t* description;
        };
        const DsoundClass entries[] = {
            // Playback: an uninitialized object that IDirectSound(8)::Initialize
            // binds to a device (names as Windows registers them).
            {L"{47D4D946-62E8-11CF-93BC-444553540000}", L"DirectSound Object"},
            {L"{3901CC3F-84B5-4FA4-BA35-AA8172B8A09B}", L"DirectSound 8.0 Object"},
            {L"{B0210780-89CD-11D0-AF08-00A0C925CD16}", L"DirectSoundCapture Object"},
            {L"{E4BCAC13-7F99-4908-9A8E-74E3BF24B6E1}", L"DirectSoundCapture8 Object"},
            {L"{FEA4300C-7959-4147-B26A-2377B9E7A91D}", L"DirectSoundFullDuplex Object"},
        };
        for (const auto& entry : entries) {
            const std::wstring clsid_root =
                std::wstring(L"Software\\Classes\\CLSID\\") + entry.clsid;
            RegNode* clsid_node = walk_path(
                m_hklm.get(), split_reg_path(clsid_root), /*create=*/true);
            if (clsid_node != nullptr) {
                clsid_node->values[L""] =
                    RegValue{RegType::Sz, {std::wstring(entry.description)}};
            }
            RegNode* inproc = walk_path(
                m_hklm.get(), split_reg_path(clsid_root + L"\\InprocServer32"),
                /*create=*/true);
            if (inproc != nullptr) {
                inproc->values[L""] = RegValue{RegType::Sz, {L"dsound.dll"s}};
                inproc->values[L"ThreadingModel"] = RegValue{RegType::Sz, {L"Both"s}};
            }
        }
    }

    // WIC imaging factory coclasses (wincodec.h CLSID_WICImagingFactory1 /
    // CLSID_WICImagingFactory2): served by windowscodecs.dll's
    // DllGetClassObject, free-threaded ("Both") like every WIC component.
    for (const wchar_t* clsid : {L"{CACAF262-9370-4615-A13B-9F5539DA4C0A}",
                                 L"{317D06E8-5F24-433D-BDF7-79CE68D8ABC2}"}) {
        RegNode* inproc = walk_path(
            m_hklm.get(),
            split_reg_path(std::wstring(L"Software\\Classes\\CLSID\\") + clsid +
                           L"\\InprocServer32"),
            /*create=*/true);
        if (inproc != nullptr) {
            inproc->values[L""] = RegValue{RegType::Sz, {L"windowscodecs.dll"s}};
            inproc->values[L"ThreadingModel"] = RegValue{RegType::Sz, {L"Both"s}};
        }
    }

    // The in-box COM classes Vitreo serves itself (quartz.dll's DirectShow
    // objects, shell32's drag-and-drop helper), registered as Windows 11
    // registers them in both views (description, InprocServer32 and
    // ThreadingModel read on winoracle, recorded in
    // tests/oracle_data/inbox_class_registration.expected): applications test
    // for a class by its key before creating it (MPC-HC picks its renderer
    // by IsCLSIDRegistered). CoCreateInstance serves these built-ins before
    // any InprocServer32 search, so the paths are never loaded.
    {
        struct InboxClass {
            const wchar_t* clsid;
            const wchar_t* description;
            const wchar_t* dll;
            const wchar_t* threading;
        };
        const InboxClass inbox[] = {
            {L"{E436EBB3-524F-11CE-9F53-0020AF0BA770}", L"Filter Graph", L"quartz.dll", L"Both"},
            {L"{E436EBB8-524F-11CE-9F53-0020AF0BA770}", L"Filter Graph no thread", L"quartz.dll", L"Both"},
            {L"{E436EBB2-524F-11CE-9F53-0020AF0BA770}", L"Filter Mapper", L"quartz.dll", L"Both"},
            {L"{CDA42200-BD88-11D0-BD4E-00A0C911CE86}", L"Filter Mapper2", L"quartz.dll", L"Both"},
            {L"{E436EBB1-524F-11CE-9F53-0020AF0BA770}", L"System Clock", L"quartz.dll", L"Both"},
            {L"{E436EBB5-524F-11CE-9F53-0020AF0BA770}", L"File Source (Async.)", L"quartz.dll", L"Both"},
            {L"{1E651CC0-B199-11D0-8212-00C04FC32C45}", L"Memory Allocator", L"quartz.dll", L"Both"},
            {L"{79376820-07D0-11CF-A24D-0020AFD79767}", L"DirectSound Audio Renderer", L"quartz.dll", L"Both"},
            {L"{51B4ABF3-748F-4E3B-A276-C828330E926A}", L"Video Mixing Renderer 9", L"quartz.dll", L"Both"},
            {L"{4657278A-411B-11D2-839A-00C04FD918D0}", L"Shell Drag and Drop helper", L"shell32.dll", L"Apartment"},
        };
        for (const auto& [view, system_dir] :
             {std::pair{L"Software\\Classes\\CLSID\\"s, L"C:\\Windows\\System32\\"s},
              std::pair{L"Software\\Classes\\WOW6432Node\\CLSID\\"s, L"C:\\Windows\\SysWOW64\\"s}}) {
            for (const auto& c : inbox) {
                const std::wstring root = view + c.clsid;
                if (RegNode* node = walk_path(m_hklm.get(), split_reg_path(root), /*create=*/true)) {
                    node->values[L""] = RegValue{RegType::Sz, {std::wstring(c.description)}};
                }
                if (RegNode* inproc = walk_path(m_hklm.get(), split_reg_path(root + L"\\InprocServer32"),
                                                /*create=*/true)) {
                    // shell32's key spells the directory as Windows wrote it.
                    const std::wstring dir = std::wstring(c.dll) == L"shell32.dll"
                                                 ? L"C:\\WINDOWS\\system32\\"s
                                                 : system_dir;
                    inproc->values[L""] = RegValue{RegType::Sz, {dir + c.dll}};
                    inproc->values[L"ThreadingModel"] = RegValue{RegType::Sz, {std::wstring(c.threading)}};
                }
            }
        }
    }

    // DirectShow's filter categories (CLSID_ActiveMovieCategories, uuids.h):
    // the Filter Mapper enumerates the categories listed under its Instance
    // key, and every Windows install lists CLSID_LegacyAmFilterCategory
    // ("DirectShow Filters", where IFilterMapper2::RegisterFilter puts a
    // filter registered without a category), in both registry views. Values
    // and key-name spelling as `reg query` shows them on Windows 11
    // (tests/oracle_data/dshow_filter_mapper_probe*.expected is the mapper's
    // own contract; the key itself is in-box data).
    for (const wchar_t* classes : {L"Software\\Classes\\CLSID\\",
                                   L"Software\\Classes\\WOW6432Node\\CLSID\\"}) {
        const std::wstring categories =
            std::wstring(classes) + L"{DA4E3DA0-D07D-11D0-BD50-00A0C911CE86}";
        if (RegNode* node = walk_path(m_hklm.get(), split_reg_path(categories), /*create=*/true)) {
            node->values[L""] = RegValue{RegType::Sz, {L"ActiveMovie Filter Categories"s}};
        }
        if (RegNode* legacy = walk_path(
                m_hklm.get(),
                split_reg_path(categories + L"\\Instance\\{083863F1-70DE-11d0-BD40-00A0C911CE86}"),
                /*create=*/true)) {
            legacy->values[L"CLSID"] =
                RegValue{RegType::Sz, {L"{083863F1-70DE-11d0-BD40-00A0C911CE86}"s}};
            legacy->values[L"FriendlyName"] = RegValue{RegType::Sz, {L"DirectShow Filters"s}};
            legacy->values[L"Merit"] = RegValue{RegType::Dword, {u32{0x00600000u}}};
        }
    }
}

/// The .bat / .cmd file associations of the command interpreter.
void Registry::seed_command_script_classes() {
    using namespace std::string_literals;

    // HKCR .bat / .cmd and their batfile / cmdfile ProgIDs, the keys ASSOC,
    // FTYPE and ShellExecute read (Learn "File Types and File Associations",
    // assoc, ftype). Values as Windows 11 has them (HKCR read on winoracle,
    // tests/oracle_data/cmd/assoc_cmd.expected): the open verb runs the
    // script itself ("%1" %*, which CreateProcess hands to cmd.exe) and the
    // runas verb names %SystemRoot%\System32\cmd.exe, Vitreo's own
    // interpreter. Keys naming components Vitreo does not ship (the
    // edit/print verbs' NOTEPAD.EXE, acppage.dll / imageres.dll resources,
    // shell extension handlers, the search PersistentHandler) are left out.
    const std::wstring classes = L"SOFTWARE\\Classes\\";
    const auto set_default = [&](const std::wstring& path, RegType type,
                                 const std::wstring& value) {
        RegNode* node = walk_path(m_hklm.get(), split_reg_path(classes + path),
                                  /*create=*/true);
        if (node != nullptr) node->values[L""] = RegValue{type, {value}};
    };
    for (const auto& [ext, progid] :
         {std::pair{L".bat"s, L"batfile"s}, std::pair{L".cmd"s, L"cmdfile"s}}) {
        set_default(ext, RegType::Sz, progid);
        set_default(progid + L"\\shell\\open\\command", RegType::Sz,
                    L"\"%1\" %*"s);
        set_default(progid + L"\\shell\\runas\\command", RegType::ExpandSz,
                    L"%SystemRoot%\\System32\\cmd.exe /C \"%1\" %*"s);
    }

    // Shortcut types (tests/oracle_data/shell_shortcut_classes.expected,
    // HKCR read on winoracle): the IsShortcut value marks a class whose
    // items the shell draws with the link overlay (SHGetFileInfo
    // SHGFI_ICON). lnkfile's FriendlyTypeName and the context-menu / property-sheet
    // handler keys name shell32 resources and handlers Vitreo does not ship
    // and are left out.
    const auto set_value = [&](const std::wstring& path, const std::wstring& name, RegValue value) {
        RegNode* node = walk_path(m_hklm.get(), split_reg_path(classes + path), /*create=*/true);
        if (node != nullptr) node->values[name] = std::move(value);
    };
    set_default(L".lnk", RegType::Sz, L"lnkfile"s);
    set_default(L"lnkfile", RegType::Sz, L"Shortcut"s);
    set_value(L"lnkfile", L"EditFlags", RegValue{RegType::Dword, {u32{1}}});
    set_value(L"lnkfile", L"IsShortcut", RegValue{RegType::Sz, {L""s}});
    set_value(L"lnkfile", L"NeverShowExt", RegValue{RegType::Sz, {L""s}});
    set_default(L".url", RegType::Sz, L"InternetShortcut"s);
    set_value(L"InternetShortcut", L"IsShortcut", RegValue{RegType::Sz, {L""s}});
    // The per-instance icon handlers (reg query HKCR\lnkfile\shellex\IconHandler
    // and HKCR\InternetShortcut\ShellEx\IconHandler on winoracle): shell32's
    // shortcut icon rules (shell_file_icons.cpp) are keyed on these CLSIDs.
    set_default(L"lnkfile\\CLSID", RegType::Sz, L"{00021401-0000-0000-C000-000000000046}"s);
    set_default(L"lnkfile\\shellex\\IconHandler", RegType::Sz,
                L"{00021401-0000-0000-C000-000000000046}"s);
    set_default(L"InternetShortcut\\CLSID", RegType::Sz, L"{FBF23B40-E3F0-101B-8488-00AA003E56F8}"s);
    set_default(L"InternetShortcut\\ShellEx\\IconHandler", RegType::Sz,
                L"{FBF23B40-E3F0-101B-8488-00AA003E56F8}"s);
    set_default(L".pif", RegType::Sz, L"piffile"s);
    set_value(L"piffile", L"IsShortcut", RegValue{RegType::Sz, {L""s}});
}

/// Windows' in-box document handlers, as Vitreo provides them: notepad.exe
/// and vitreo_open.exe hand the document to the host's text editor, default
/// browser or default app (app/cli/commands/dll_registry_host_documents.cpp).
///
/// Classes and values as Windows 11 names them (HKCR read on winoracle;
/// tools/oracle_probe/shell_noassoc_probe.expected [inbox] lists the program
/// Windows associates with each extension): .txt -> txtfilelegacy, .htm/.html
/// -> htmlfile, .xht/.xhtml -> xhtmlfile, .mht/.mhtml -> mhtmlfile, .svg ->
/// svgfile, .css -> CSSfile, .gif -> giffile, .jpg/.jpeg/.jpe -> jpegfile,
/// .jfif -> pjpegfile, .png -> pngfile, .jxr/.wdp -> wdpfile, .url ->
/// InternetShortcut, with their Content Type and PerceivedType values;
/// Applications\notepad.exe and txtfilelegacy's open / print / printto
/// commands. Where Windows resolves the open verb through its per-user
/// default (UserChoice, an AppX package) rather than a class key, the verb is
/// registered under SystemFileAssociations (by extension, or by PerceivedType
/// text / image), which the shell searches after the ProgID (Learn "Perceived
/// Types and Application Registration"). The web types open with the host's
/// default browser (Windows: Edge), the image types and .pdf with the host's
/// default app for the file, the text types with the host's default text
/// editor (Windows: Notepad).
void Registry::seed_inbox_document_classes() {
    using namespace std::string_literals;
    const std::wstring classes = L"SOFTWARE\\Classes\\";
    const auto set_value = [&](const std::wstring& path, const std::wstring& name, RegType type,
                               const std::wstring& value) {
        RegNode* node = walk_path(m_hklm.get(), split_reg_path(classes + path), /*create=*/true);
        if (node != nullptr) node->values[name] = RegValue{type, {value}};
    };
    const auto set_default = [&](const std::wstring& path, RegType type, const std::wstring& value) {
        set_value(path, L"", type, value);
    };
    const std::wstring notepad = L"%SystemRoot%\\system32\\NOTEPAD.EXE";
    const std::wstring open = L"\"%SystemRoot%\\System32\\vitreo_open.exe\"";
    const auto verb = [&](const std::wstring& cls, const std::wstring& name, const std::wstring& command) {
        set_default(cls + L"\\shell\\" + name + L"\\command", RegType::ExpandSz, command);
    };

    // Notepad.
    verb(L"Applications\\notepad.exe", L"open", notepad + L" %1");
    verb(L"Applications\\notepad.exe", L"print", notepad + L" /p %1");
    set_default(L"txtfilelegacy", RegType::Sz, L"Text Document"s);
    verb(L"txtfilelegacy", L"open", notepad + L" %1");
    verb(L"txtfilelegacy", L"print", notepad + L" /p %1");
    verb(L"txtfilelegacy", L"printto", L"%SystemRoot%\\system32\\notepad.exe /pt \"%1\" \"%2\" \"%3\" \"%4\""s);
    verb(L"SystemFileAssociations\\text", L"open", notepad + L" %1");
    verb(L"SystemFileAssociations\\text", L"edit", notepad + L" %1");
    verb(L"CSSfile", L"open", notepad + L" %1");

    struct Ext {
        const wchar_t* ext;
        const wchar_t* progid;        // Windows' class for it, or empty
        const wchar_t* content_type;  // or empty
        const wchar_t* perceived;     // or empty
    };
    static constexpr Ext kExts[] = {
        {L".txt", L"txtfilelegacy", L"text/plain", L"text"},
        {L".css", L"CSSfile", L"text/css", L"text"},
        {L".ini", L"", L"", L"text"},
        {L".htm", L"htmlfile", L"text/html", L"text"},
        {L".html", L"htmlfile", L"text/html", L"text"},
        {L".xht", L"xhtmlfile", L"application/xhtml+xml", L""},
        {L".xhtml", L"xhtmlfile", L"application/xhtml+xml", L""},
        {L".mht", L"mhtmlfile", L"message/rfc822", L""},
        {L".mhtml", L"mhtmlfile", L"message/rfc822", L""},
        {L".svg", L"svgfile", L"image/svg+xml", L""},
        {L".xml", L"", L"text/xml", L"text"},
        {L".pdf", L"", L"application/pdf", L""},
        {L".gif", L"giffile", L"image/gif", L"image"},
        {L".jpg", L"jpegfile", L"image/jpeg", L"image"},
        {L".jpeg", L"jpegfile", L"image/jpeg", L"image"},
        {L".jpe", L"jpegfile", L"image/jpeg", L"image"},
        {L".jfif", L"pjpegfile", L"image/jpeg", L"image"},
        {L".png", L"pngfile", L"image/png", L"image"},
        {L".jxr", L"wdpfile", L"image/vnd.ms-photo", L"image"},
        {L".wdp", L"wdpfile", L"image/vnd.ms-photo", L"image"},
        {L".dib", L"", L"image/bmp", L"image"},
        {L".emf", L"", L"image/x-emf", L"image"},
        {L".wmf", L"", L"image/x-wmf", L"image"},
        {L".avci", L"", L"", L"image"},
        {L".avif", L"", L"", L"image"},
        {L".heic", L"", L"", L"image"},
        {L".heif", L"", L"", L"image"},
        {L".hif", L"", L"", L"image"},
        {L".rle", L"", L"", L"image"},
    };
    for (const Ext& e : kExts) {
        // Values an installer already wrote stay (it may own the type).
        RegNode* node = walk_path(m_hklm.get(), split_reg_path(classes + e.ext), /*create=*/true);
        if (node == nullptr) continue;
        if (*e.progid && node->values.find(L"") == node->values.end())
            node->values[L""] = RegValue{RegType::Sz, {std::wstring(e.progid)}};
        if (*e.content_type && node->values.find(L"Content Type") == node->values.end())
            node->values[L"Content Type"] = RegValue{RegType::Sz, {std::wstring(e.content_type)}};
        if (*e.perceived && node->values.find(L"PerceivedType") == node->values.end())
            node->values[L"PerceivedType"] = RegValue{RegType::Sz, {std::wstring(e.perceived)}};
    }
    // Web documents: the default browser.
    for (const wchar_t* cls : {L"htmlfile", L"xhtmlfile", L"mhtmlfile", L"svgfile",
                               L"SystemFileAssociations\\.xml"}) {
        verb(cls, L"open", open + L" /browser \"%1\"");
        verb(cls, L"print", open + L" /print \"%1\"");
    }
    set_default(L"htmlfile", RegType::Sz, L"HTML Document"s);
    // Images and PDF: the host's default app for the file.
    for (const wchar_t* cls : {L"giffile", L"jpegfile", L"pjpegfile", L"pngfile", L"wdpfile",
                               L"SystemFileAssociations\\image", L"SystemFileAssociations\\.pdf"}) {
        verb(cls, L"open", open + L" \"%1\"");
        verb(cls, L"print", open + L" /print \"%1\"");
    }
    // The other text types Windows opens with Notepad and registers no class for.
    for (const wchar_t* ext : {L".cdxml", L".compositefont", L".config", L".datasource", L".inf", L".json",
                               L".log", L".properties", L".ps1", L".ps1xml", L".psd1", L".psm1", L".pssc",
                               L".scp", L".sct", L".wsc", L".wtx"}) {
        verb(L"SystemFileAssociations\\"s + ext, L"open", notepad + L" %1");
    }
    // Internet shortcuts: ieframe.dll's OpenURL, the URL with its host app.
    verb(L"InternetShortcut", L"open", open + L" /url \"%1\"");
}

/// Per-user and common shell folders and the Run/RunOnce keys.
void Registry::seed_shell_folder_defaults() {
    using namespace std::string_literals;

    // Pre-populate the per-user shell folder paths. Windows always has
    // HKCU\...\Explorer\Shell Folders. Installers read "Programs" and
    // "Desktop" from it to place shortcuts, and abort with
    // "No program start menu found." when the key is missing. Use the
    // capsule-local guest paths under C:\.
    auto seed_shell_folders = [this](RegNode* root) {
        if (!root) return;
        auto sf_parts = split_reg_path(
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders");
        RegNode* sf = walk_path(root, sf_parts, /*create=*/true);
        if (!sf) return;
        auto set = [&](const wchar_t* name, const wchar_t* path) {
            sf->values[name] = RegValue{RegType::Sz, {std::wstring(path)}};
        };
        set(L"Desktop",    L"C:\\Windows\\Desktop");
        set(L"Programs",   L"C:\\Windows\\Start Menu\\Programs");
        set(L"Start Menu", L"C:\\Windows\\Start Menu");
        set(L"Startup",    L"C:\\Windows\\Start Menu\\Programs\\Startup");
        set(L"Personal",   L"C:\\My Documents");
        set(L"Favorites",  L"C:\\Windows\\Favorites");
        set(L"Fonts",      L"C:\\Windows\\Fonts");
        set(L"SendTo",     L"C:\\Windows\\SendTo");
        set(L"Recent",     L"C:\\Windows\\Recent");
        set(L"AppData",    L"C:\\Windows\\Application Data");
        set(L"Templates",  L"C:\\Windows\\ShellNew");
    };
    seed_shell_folders(m_hkcu.get());

    // Windows publishes per-user and per-machine Run/RunOnce keys as the
    // standard registration points for logon applications.  Installers open
    // these keys without creating them before writing their startup value.
    for (const wchar_t* relative : {
             L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
             L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce"}) {
        auto run_parts = split_reg_path(relative);
        (void)walk_path(m_hkcu.get(), run_parts, /*create=*/true);
        (void)walk_path(m_hklm.get(), run_parts, /*create=*/true);
    }

    // HKCU\...\Internet Settings with ProxyEnable = 0: every Windows profile
    // has the key and the value (winoracle: REG_DWORD 0 on a profile with no
    // proxy), and the capsule has no proxy. The .NET class library reads it
    // unconditionally when it builds the default web proxy (Mono's
    // AutoWebProxyScriptEngine.InitializeRegistryGlobalProxy unboxes it and
    // throws when the key is missing).
    if (RegNode* inet = walk_path(m_hkcu.get(),
                                  split_reg_path(L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings"),
                                  /*create=*/true)) {
        if (inet->values.find(L"ProxyEnable") == inet->values.end())
            inet->values[L"ProxyEnable"] = RegValue{RegType::Dword, {u32{0}}};
    }

    // The Windows 11 light theme with the default accent, as winoracle's
    // profile has it. Vitreo presents this theme everywhere: GetSysColor's
    // defaults, UISettings.GetColorValue (Accent 0,120,212) and these values
    // agree. Following the host's appearance is a later, system-wide change.
    if (RegNode* personalize = walk_path(
            m_hkcu.get(),
            split_reg_path(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"),
            /*create=*/true)) {
        for (const auto& [name, value] : {std::pair{L"AppsUseLightTheme", u32{1}},
                                          std::pair{L"SystemUsesLightTheme", u32{1}},
                                          std::pair{L"EnableTransparency", u32{1}},
                                          std::pair{L"ColorPrevalence", u32{0}}}) {
            if (personalize->values.find(name) == personalize->values.end())
                personalize->values[name] = RegValue{RegType::Dword, {value}};
        }
    }
    if (RegNode* dwm = walk_path(m_hkcu.get(), split_reg_path(L"Software\\Microsoft\\Windows\\DWM"),
                                 /*create=*/true)) {
        // AccentColor is 0xAABBGGRR; ColorizationColor 0xAARRGGBB.
        for (const auto& [name, value] : {std::pair{L"AccentColor", u32{0xFFD47800u}},
                                          std::pair{L"ColorizationColor", u32{0xC40078D4u}},
                                          std::pair{L"ColorPrevalence", u32{0}}}) {
            if (dwm->values.find(name) == dwm->values.end())
                dwm->values[name] = RegValue{RegType::Dword, {value}};
        }
    }

    // Common (all-users) shell folders under HKLM. PathGetSpecialFolder and
    // SHGetFolderPath fall back to these.
    {
        auto sf_parts = split_reg_path(
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders");
        RegNode* sf = walk_path(m_hklm.get(), sf_parts, /*create=*/true);
        if (sf) {
            auto set = [&](const wchar_t* name, const wchar_t* path) {
                sf->values[name] = RegValue{RegType::Sz, {std::wstring(path)}};
            };
            set(L"Common Desktop",
                L"C:\\Users\\Public\\Desktop");
            set(L"Common Start Menu",
                L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu");
            set(L"Common Programs",
                L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs");
            set(L"Common Startup",
                L"C:\\ProgramData\\Microsoft\\Windows\\Start Menu\\Programs\\Startup");
            set(L"Common AppData", L"C:\\ProgramData");
        }
    }
}

/// Tcpip/Dnscache parameters, the SCSI device map, atapi and msiserver.
void Registry::seed_service_and_device_defaults() {
    using namespace std::string_literals;

    // Name resolution requires
    // HKLM\SYSTEM\CurrentControlSet\Services\Tcpip\Parameters to exist so
    // RegOpenKey(KEY_NOTIFY) and RegNotifyChangeKeyValue can start. If the
    // watch fails, that guest publishes an empty DNS configuration and name
    // resolution never starts.
    {
        auto seed_svc = [this](const wchar_t* relative) {
            auto parts = split_reg_path(relative);
            return walk_path(m_hklm.get(), parts, /*create=*/true);
        };
        RegNode* tcpip = seed_svc(
            L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters");
        if (tcpip) {
            // Space-separated list. The same guest also reads adapters via
            // GetAdaptersAddresses. Keep a reachable public resolver as a
            // fallback NameServer for registry-based readers.
            if (tcpip->values.find(L"NameServer") == tcpip->values.end()) {
                tcpip->values[L"NameServer"] =
                    RegValue{RegType::Sz, {L"1.1.1.1"s}};
            }
            if (tcpip->values.find(L"Domain") == tcpip->values.end()) {
                tcpip->values[L"Domain"] = RegValue{RegType::Sz, {L""s}};
            }
            if (tcpip->values.find(L"SearchList") == tcpip->values.end()) {
                tcpip->values[L"SearchList"] = RegValue{RegType::Sz, {L""s}};
            }
        }
        (void)seed_svc(
            L"SYSTEM\\CurrentControlSet\\Services\\Tcpip6\\Parameters");
        (void)seed_svc(
            L"SYSTEM\\CurrentControlSet\\Services\\Dnscache\\Parameters");
    }

    // HKLM\HARDWARE\DEVICEMAP\Scsi. Windows always publishes ATAPI/SCSI
    // CD-ROM targets here. CD authentication checks open
    // "HARDWARE\Devicemap\SCSI\SCSI Port 0" after IOCTL_SCSI_GET_ADDRESS and
    // refuse authentication when the map is missing. Use a plain ATAPI
    // identifier. Guest protectors blacklist virtual-machine firmware names.
    {
        auto port_parts = split_reg_path(L"HARDWARE\\DEVICEMAP\\Scsi\\Scsi Port 0");
        RegNode* port = walk_path(m_hklm.get(), port_parts, /*create=*/true);
        if (port) {
            port->values[L"Driver"] = RegValue{RegType::Sz, {L"atapi"s}};
            port->values[L"FirstBus"] = RegValue{RegType::Dword, {u32{0}}};
            port->values[L"MaxInitiatorBus"] =
                RegValue{RegType::Dword, {u32{0}}};
            // Optional port resources some CD checks query after Driver.
            port->values[L"Interrupt"] = RegValue{RegType::Dword, {u32{11}}};
            port->values[L"IOAddress"] =
                RegValue{RegType::Dword, {u32{0x1F0}}};
        }
        auto lun_parts = split_reg_path(
            L"HARDWARE\\DEVICEMAP\\Scsi\\Scsi Port 0\\Scsi Bus 0\\"
            L"Target Id 0\\Logical Unit Id 0");
        RegNode* lun = walk_path(m_hklm.get(), lun_parts, /*create=*/true);
        if (lun) {
            // Inquiry-style Identifier: 8-char vendor + 16-char product + rev.
            lun->values[L"Identifier"] = RegValue{
                RegType::Sz, {L"LITEON  DVDRW SHW-160P6LSHS0P"s}};
            lun->values[L"Type"] =
                RegValue{RegType::Sz, {L"CdRomPeripheral"s}};
            lun->values[L"DeviceName"] =
                RegValue{RegType::Sz, {L"CdRom0"s}};
        }
        // Companion service key referenced via the port Driver value.
        auto atapi_parts =
            split_reg_path(L"SYSTEM\\CurrentControlSet\\Services\\atapi");
        RegNode* atapi = walk_path(m_hklm.get(), atapi_parts, /*create=*/true);
        if (atapi) {
            atapi->values[L"Type"] = RegValue{RegType::Dword, {u32{1}}};
            atapi->values[L"Start"] = RegValue{RegType::Dword, {u32{0}}};
            atapi->values[L"ErrorControl"] =
                RegValue{RegType::Dword, {u32{1}}};
            atapi->values[L"Group"] =
                RegValue{RegType::Sz, {L"SCSI Miniport"s}};
            atapi->values[L"ImagePath"] = RegValue{
                RegType::ExpandSz,
                {L"System32\\drivers\\atapi.sys"s}};
            atapi->values[L"DisplayName"] =
                RegValue{RegType::Sz, {L"Standard IDE/ESDI Hard Disk Controller"s}};
        }
    }

    // The Windows Installer service (Learn "Windows Installer Service"):
    // msiserver, a demand-start own-process service running msiexec.exe /V
    // as LocalSystem. Clients (MsiInstallProduct, msiexec /i) start it
    // through the SCM. The ImagePath is written expanded: this SCM does not
    // expand REG_EXPAND_SZ image paths (Windows stores
    // "%systemroot%\system32\msiexec.exe /V").
    {
        RegNode* msiserver = walk_path(
            m_hklm.get(), split_reg_path(L"SYSTEM\\CurrentControlSet\\Services\\msiserver"),
            /*create=*/true);
        if (msiserver != nullptr) {
            msiserver->values[L"Type"] = RegValue{RegType::Dword, {u32{0x10}}};
            msiserver->values[L"Start"] = RegValue{RegType::Dword, {u32{3}}};
            msiserver->values[L"ErrorControl"] = RegValue{RegType::Dword, {u32{1}}};
            msiserver->values[L"ImagePath"] = RegValue{
                RegType::ExpandSz, {L"C:\\Windows\\system32\\msiexec.exe /V"s}};
            msiserver->values[L"ObjectName"] = RegValue{RegType::Sz, {L"LocalSystem"s}};
            msiserver->values[L"DisplayName"] = RegValue{RegType::Sz, {L"Windows Installer"s}};
        }
    }
}

/// The 32-bit registry view copies and the .NETFramework InstallRoot values.
void Registry::seed_wow64_view_defaults() {
    using namespace std::string_literals;

    // The 32-bit registry view (Learn, "Registry Redirector"). 64-bit
    // Windows ships every key below in both views: the redirected ones as a
    // second copy under SOFTWARE\WOW6432Node, the 32-bit COM classes under
    // SOFTWARE\Classes\WOW6432Node\CLSID, measured in
    // tests/oracle_data/wow64_registry_seeds.x86.expected. Shared keys
    // (FontSubstitutes, the ProgIDs, HKCU\Software, SYSTEM) have one copy.
    {
        const auto mirror = [](const auto& self, const RegNode* from, RegNode* to) -> void {
            for (const auto& [name, value] : from->values) to->values[name] = value;
            for (const auto& [name, child] : from->children) {
                auto& target = to->children[name];
                if (!target) target = std::make_unique<RegNode>(child->name);
                self(self, child.get(), target.get());
            }
        };
        const auto mirror_path = [&](const wchar_t* native, const wchar_t* wow) {
            RegNode* from = walk_path(m_hklm.get(), split_reg_path(native), /*create=*/false);
            RegNode* to = walk_path(m_hklm.get(), split_reg_path(wow), /*create=*/true);
            if (from != nullptr && to != nullptr) mirror(mirror, from, to);
            return to;
        };
        (void)mirror_path(L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                          L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows NT\\CurrentVersion");
        // FontSubstitutes is shared: the 32-bit view opens the native key.
        if (RegNode* nt32 = walk_path(m_hklm.get(),
                                      split_reg_path(L"SOFTWARE\\WOW6432Node\\Microsoft\\"
                                                     L"Windows NT\\CurrentVersion"),
                                      /*create=*/false)) {
            nt32->children.erase(L"FontSubstitutes");
        }
        (void)mirror_path(L"SOFTWARE\\Microsoft\\DirectX",
                          L"SOFTWARE\\WOW6432Node\\Microsoft\\DirectX");
        if (RegNode* cv32 = walk_path(m_hklm.get(),
                                      split_reg_path(L"SOFTWARE\\WOW6432Node\\Microsoft\\"
                                                     L"Windows\\CurrentVersion"),
                                      /*create=*/true)) {
            // The 32-bit view's ProgramFilesDir and CommonFilesDir name the
            // x86 directories; CommonFilesPath is a Vitreo-only native seed.
            cv32->values[L"ProgramFilesDir"] =
                RegValue{RegType::Sz, {L"C:\\Program Files (x86)"s}};
            cv32->values[L"CommonFilesDir"] =
                RegValue{RegType::Sz, {L"C:\\Program Files (x86)\\Common Files"s}};
            cv32->values[L"ProgramFilesDir (x86)"] =
                RegValue{RegType::Sz, {L"C:\\Program Files (x86)"s}};
            cv32->values[L"CommonFilesDir (x86)"] =
                RegValue{RegType::Sz, {L"C:\\Program Files (x86)\\Common Files"s}};
            cv32->values[L"ProgramFilesPath"] =
                RegValue{RegType::ExpandSz, {L"%ProgramFiles%"s}};
            cv32->values[L"ProgramW6432Dir"] =
                RegValue{RegType::Sz, {L"C:\\Program Files"s}};
            cv32->values[L"CommonW6432Dir"] =
                RegValue{RegType::Sz, {L"C:\\Program Files\\Common Files"s}};
        }
        for (const wchar_t* key : {L"Run", L"RunOnce", L"Explorer\\Shell Folders"}) {
            const std::wstring native =
                std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\") + key;
            const std::wstring wow =
                std::wstring(L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\") + key;
            (void)mirror_path(native.c_str(), wow.c_str());
        }
        // HKLM\SOFTWARE\Microsoft\.NETFramework\InstallRoot: the directory
        // the OS .NET shim (mscoree.dll, an OS component since Windows 8:
        // netfx-mscoree_dll 10.0.26100 in WinSxS, "donoteverremove") and the
        // runtimes it loads (mscoreei.dll, clr.dll) find every Framework
        // version under. Windows ships it per view (wow64_registry_seeds
        // .x86.expected: Framework64\ native, Framework\ in WOW6432Node); the
        // .NET Framework 4 redistributable does not write it. Vitreo provides
        // that OS shim (src/winapi/system/mscoree), so the value is part of
        // the OS here too. Nothing else of .NET is seeded: the Framework
        // itself, its Policy and NDP keys, belong to whatever installs it.
        if (RegNode* net = walk_path(m_hklm.get(), split_reg_path(L"SOFTWARE\\Microsoft\\.NETFramework"),
                                     /*create=*/true)) {
            net->values[L"InstallRoot"] =
                RegValue{RegType::Sz, {L"C:\\Windows\\Microsoft.NET\\Framework64\\"s}};
        }
        if (RegNode* net32 = walk_path(m_hklm.get(),
                                       split_reg_path(L"SOFTWARE\\WOW6432Node\\Microsoft\\.NETFramework"),
                                       /*create=*/true)) {
            net32->values[L"InstallRoot"] =
                RegValue{RegType::Sz, {L"C:\\Windows\\Microsoft.NET\\Framework\\"s}};
        }

        // Every OS COM class seeded above is registered for both bitnesses
        // (msxml3/msxml6, dsound, windowscodecs: InprocServer32 in
        // Classes\CLSID and Classes\WOW6432Node\CLSID). The bare server
        // names resolve to the caller's own System32 or SysWOW64 copy.
        (void)mirror_path(L"SOFTWARE\\Classes\\CLSID",
                          L"SOFTWARE\\Classes\\WOW6432Node\\CLSID");
    }
}

/// The legacy CryptoAPI provider catalogue: HKLM\SOFTWARE\Microsoft\
/// Cryptography\Defaults\Provider (one key per CSP: Image Path, SigInFile,
/// Type) and Provider Types (one "Type NNN" key per type: Name of the type's
/// default CSP, TypeName), as a fresh Windows 11 has them in both registry
/// views (reg query on winoracle; CryptGetDefaultProvider reads Name,
/// tools/oracle_probe/advapi_safer/capi_default_safer_probe*.expected). The
/// Microsoft Base Smart Card Crypto Provider is left out: Vitreo has no
/// smart-card CSP.
void Registry::seed_crypto_provider_defaults() {
    struct Provider {
        const wchar_t* name;
        const wchar_t* image;
        u32 type;
    };
    static constexpr Provider kProviders[] = {
        {L"Microsoft Base Cryptographic Provider v1.0", L"%SystemRoot%\\system32\\rsaenh.dll", 1},
        {L"Microsoft Base DSS and Diffie-Hellman Cryptographic Provider", L"%SystemRoot%\\system32\\dssenh.dll", 13},
        {L"Microsoft Base DSS Cryptographic Provider", L"%SystemRoot%\\system32\\dssenh.dll", 3},
        {L"Microsoft DH SChannel Cryptographic Provider", L"%SystemRoot%\\system32\\dssenh.dll", 18},
        {L"Microsoft Enhanced Cryptographic Provider v1.0", L"%SystemRoot%\\system32\\rsaenh.dll", 1},
        {L"Microsoft Enhanced DSS and Diffie-Hellman Cryptographic Provider", L"%SystemRoot%\\system32\\dssenh.dll", 13},
        {L"Microsoft Enhanced RSA and AES Cryptographic Provider", L"%SystemRoot%\\system32\\rsaenh.dll", 24},
        {L"Microsoft RSA SChannel Cryptographic Provider", L"%SystemRoot%\\system32\\rsaenh.dll", 12},
        {L"Microsoft Strong Cryptographic Provider", L"%SystemRoot%\\system32\\rsaenh.dll", 1},
    };
    struct Type {
        const wchar_t* key;
        const wchar_t* name;
        const wchar_t* type_name;
    };
    static constexpr Type kTypes[] = {
        {L"Type 001", L"Microsoft Strong Cryptographic Provider", L"RSA Full (Signature and Key Exchange)"},
        {L"Type 003", L"Microsoft Base DSS Cryptographic Provider", L"DSS Signature"},
        {L"Type 012", L"Microsoft RSA SChannel Cryptographic Provider", L"RSA SChannel"},
        {L"Type 013", L"Microsoft Enhanced DSS and Diffie-Hellman Cryptographic Provider",
         L"DSS Signature with Diffie-Hellman Key Exchange"},
        {L"Type 018", L"Microsoft DH SChannel Cryptographic Provider", L"Diffie-Hellman SChannel"},
        {L"Type 024", L"Microsoft Enhanced RSA and AES Cryptographic Provider", L"RSA Full and AES"},
    };
    for (const wchar_t* view : {L"SOFTWARE\\Microsoft\\Cryptography\\Defaults\\",
                                L"SOFTWARE\\WOW6432Node\\Microsoft\\Cryptography\\Defaults\\"}) {
        const std::wstring base(view);
        for (const Provider& p : kProviders) {
            RegNode* node = walk_path(m_hklm.get(), split_reg_path(base + L"Provider\\" + p.name), /*create=*/true);
            if (node == nullptr) continue;
            node->values[L"Image Path"] = RegValue{RegType::Sz, {std::wstring(p.image)}};
            node->values[L"SigInFile"] = RegValue{RegType::Dword, {u32{0}}};
            node->values[L"Type"] = RegValue{RegType::Dword, {p.type}};
        }
        for (const Type& t : kTypes) {
            RegNode* node = walk_path(m_hklm.get(), split_reg_path(base + L"Provider Types\\" + t.key), /*create=*/true);
            if (node == nullptr) continue;
            node->values[L"Name"] = RegValue{RegType::Sz, {std::wstring(t.name)}};
            node->values[L"TypeName"] = RegValue{RegType::Sz, {std::wstring(t.type_name)}};
        }
    }
}

} // namespace vitreo::capsule
