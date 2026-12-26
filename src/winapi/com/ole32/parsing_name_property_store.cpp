// SPDX-License-Identifier: LGPL-2.1-only
/// @file parsing_name_property_store.cpp
/// @brief SHGetPropertyStoreFromParsingName (shobjidl_core.h).
///
/// Learn gives the signature and the flag meanings; every result below is
/// measured, tools/oracle_probe/propstore_from_parsing_name_probe{32,64}:
///   * The name is parsed first, before COM's state or the flags are looked
///     at: a NULL name, and a name holding any of < > " | ? * or a forward
///     slash, is E_INVALIDARG; a name that is relative or names nothing is
///     HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND).
///   * Then a thread outside every apartment gets CO_E_NOTINITIALIZED.
///   * Then the flags choose the store (property_store_for_flags).
///   * Then the interface: IUnknown, IPropertyStore and
///     IPropertyStoreCapabilities; anything else is E_NOINTERFACE.
///   * *ppv is NULL on every failure. A NULL ppv faults in the caller on
///     Windows; here it is E_POINTER.

#include "parsing_name_property_store.hpp"

#include "com_core.hpp"
#include "com_core_internal.hpp"
#include "com_wasapi_internal.hpp"
#include "ole_guid_internal.hpp"
#include "shell_item_dialogs.hpp"
#include "winapi/core/marshaler.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ole32 {

namespace {

// propsys.h GETPROPERTYSTOREFLAGS.
constexpr u32 GPS_HANDLERPROPERTIESONLY = 0x1, GPS_READWRITE = 0x2,
              GPS_TEMPORARY = 0x4, GPS_FASTPROPERTIESONLY = 0x8,
              GPS_DELAYCREATION = 0x20, GPS_BESTEFFORT = 0x40,
              GPS_EXTRINSICPROPERTIESONLY = 0x400,
              GPS_VOLATILEPROPERTIESONLY = 0x1000, GPS_MASK_VALID = 0x1fff;

constexpr u32 kFileNotFound = 0x80070002u;   // ERROR_FILE_NOT_FOUND
constexpr u32 kBadNetName = 0x80070043u;     // ERROR_BAD_NET_NAME
constexpr u32 kNotInitialized = 0x800401F0u; // CO_E_NOTINITIALIZED

// propsys.h IPropertyStoreCapabilities.
constexpr Guid kIidPropertyStoreCapabilities{
    0xc8e2d566, 0x186e, 0x4d49, {0xbf, 0x41, 0x69, 0x09, 0xea, 0xd5, 0x6a, 0xcc}};

void unimplemented_once(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> logged;
    std::lock_guard lock(mutex);
    if (std::find(logged.begin(), logged.end(), what) != logged.end()) return;
    logged.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHGetPropertyStoreFromParsingName: %s\n",
                 what);
}

bool ends_with_lnk(const std::string& path) {
    if (path.size() < 4) return false;
    std::string tail = path.substr(path.size() - 4);
    std::transform(tail.begin(), tail.end(), tail.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return tail == ".lnk";
}

}  // namespace

ParsingNameStoreChoice property_store_for_flags(u32 flags,
                                                ParsingNameItem item) noexcept {
    constexpr ParsingNameStoreChoice invalid{com::E_INVALIDARG, ParsingNameStore::None};
    if ((flags & ~GPS_MASK_VALID) != 0) return invalid;
    // GPS_TEMPORARY wins over every other bit, the ones Learn says it cannot
    // be combined with included.
    if ((flags & GPS_TEMPORARY) != 0) return {com::S_OK, ParsingNameStore::Temporary};
    const bool handler_only = (flags & GPS_HANDLERPROPERTIESONLY) != 0;
    const bool read_write = (flags & GPS_READWRITE) != 0;
    const bool fast = (flags & GPS_FASTPROPERTIESONLY) != 0;
    const bool delay = (flags & GPS_DELAYCREATION) != 0;
    const bool best_effort = (flags & GPS_BESTEFFORT) != 0;
    const bool extrinsic_only = (flags & GPS_EXTRINSICPROPERTIESONLY) != 0;
    const bool volatile_only = (flags & GPS_VOLATILEPROPERTIESONLY) != 0;
    if ((fast || delay) && (handler_only || read_write)) return invalid;
    if (best_effort && read_write) return invalid;
    if (extrinsic_only && volatile_only) return invalid;
    if (extrinsic_only || volatile_only) {
        if (handler_only || fast) return invalid;
        if (volatile_only) return {com::S_OK, ParsingNameStore::VolatileOnly};
        // The secondary-stream store exists only as a delayed one.
        if (delay) return {com::S_OK, ParsingNameStore::ExtrinsicDelayed};
        return {E_FAIL, ParsingNameStore::None};
    }
    if (handler_only || read_write) {
        switch (item) {
        case ParsingNameItem::Link:
            return {com::S_OK, read_write ? ParsingNameStore::HandlerReadWrite
                                          : ParsingNameStore::HandlerReadOnly};
        case ParsingNameItem::File:
            return {E_FAIL, ParsingNameStore::None};          // no handler
        case ParsingNameItem::Folder:
            return {E_NOINTERFACE, ParsingNameStore::None};
        }
    }
    return {com::S_OK, ParsingNameStore::Full};
}

u32 ShellItemDialogs::create_property_store_from_parsing_name(Marshaler& m) {
    // SHSTDAPI SHGetPropertyStoreFromParsingName(PCWSTR pszPath, IBindCtx* pbc,
    //     GETPROPERTYSTOREFLAGS flags, REFIID riid, void** ppv)
    const GuestAddr name_ptr = m.arg_ptr(0);
    const GuestAddr bind_context = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr iid_ptr = m.arg_ptr(3);
    const GuestAddr out = m.arg_ptr(4);
    if (out == 0) return com::E_POINTER;
    (void)m.write_ptr(out, 0);
    if (name_ptr == 0) return com::E_INVALIDARG;
    const std::string name = m.read_wide_string(name_ptr).value_or("");
    if (name.find_first_of("<>\"|?*/") != std::string::npos) return com::E_INVALIDARG;

    const bool shell_namespace = name.empty() || name.rfind("::", 0) == 0;
    std::optional<std::string> path;
    if (!shell_namespace) {
        if (name.rfind("\\\\", 0) == 0) {
            unimplemented_once("a UNC parsing name");
            return kBadNetName;   // measured for a host that does not answer
        }
        path = canonical_path(name);
        if (!path) return kFileNotFound;
    }
    if (!m_com.thread_in_apartment(m)) return kNotInitialized;

    ParsingNameItem item = ParsingNameItem::Folder;   // namespace folders behave as one
    if (path) {
        struct stat st{};
        const auto host = host_path(*path);
        const bool is_dir = host && ::stat(host->c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        item = is_dir ? ParsingNameItem::Folder
                      : ends_with_lnk(*path) ? ParsingNameItem::Link : ParsingNameItem::File;
    }
    const ParsingNameStoreChoice choice = property_store_for_flags(flags, item);
    if (choice.kind == ParsingNameStore::None) {
        if (item == ParsingNameItem::File && choice.hr == E_FAIL &&
            (flags & (GPS_HANDLERPROPERTIESONLY | GPS_READWRITE)) != 0) {
            // Measured for .txt, which has no property handler. Other file
            // types do have one on Windows (executables, images, media).
            unimplemented_once("property handlers for files other than shortcuts");
        }
        return choice.hr;
    }

    std::optional<Guid> iid;
    if (iid_ptr != 0) {
        if (auto read = m.read_struct<Guid>(iid_ptr); read.is_ok()) iid = read.value();
    }
    if (!iid || (!guid_equal(*iid, IID_IUNKNOWN) && !guid_equal(*iid, IID_IPROPERTYSTORE) &&
                 !guid_equal(*iid, kIidPropertyStoreCapabilities))) {
        return E_NOINTERFACE;
    }
    if (bind_context != 0) unimplemented_once("a bind context");

    switch (choice.kind) {
    case ParsingNameStore::Temporary:
        unimplemented_once("GPS_TEMPORARY stores");
        break;
    case ParsingNameStore::Full:
        unimplemented_once("the read-only store of file-system and handler properties");
        break;
    case ParsingNameStore::HandlerReadOnly:
    case ParsingNameStore::HandlerReadWrite:
        unimplemented_once("the shortcut property handler's store");
        break;
    case ParsingNameStore::VolatileOnly:
        unimplemented_once("GPS_VOLATILEPROPERTIESONLY stores");
        break;
    case ParsingNameStore::ExtrinsicDelayed:
        unimplemented_once("GPS_EXTRINSICPROPERTIESONLY stores");
        break;
    case ParsingNameStore::None:
        break;
    }
    std::fprintf(stderr,
                 "[shell32] SHGetPropertyStoreFromParsingName(\"%s\", flags=0x%x) -> E_NOTIMPL\n",
                 name.c_str(), flags);
    return com::E_NOTIMPL;
}

}  // namespace vitreo::winapi::ole32
