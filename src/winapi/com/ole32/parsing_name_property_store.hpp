// SPDX-License-Identifier: LGPL-2.1-only
/// @file parsing_name_property_store.hpp
/// @brief Which property store SHGetPropertyStoreFromParsingName builds for a
///        GETPROPERTYSTOREFLAGS value (propsys.h), and when it refuses.
///
/// Learn's "cannot be combined with" notes are not what Windows enforces;
/// the rule here reproduces all 8,192 values of GPS_MASK_VALID for a
/// shortcut, a plain file and a folder
/// (tools/oracle_probe/propstore_from_parsing_name_probe "sweep" lines).
#pragma once

#include <vitreo/common.hpp>

namespace vitreo::winapi::inline ole32 {

/// What the parsing name resolved to.
enum class ParsingNameItem : u8 {
    Link,    ///< a .lnk file: it has a property handler
    File,    ///< a file with no property handler
    Folder,  ///< a directory
};

enum class ParsingNameStore : u8 {
    None,              ///< refused: see ParsingNameStoreChoice::hr
    Temporary,         ///< GPS_TEMPORARY: empty, writable, never saved
    Full,              ///< file-system and handler properties, read-only
    HandlerReadOnly,   ///< GPS_HANDLERPROPERTIESONLY
    HandlerReadWrite,  ///< GPS_READWRITE
    VolatileOnly,      ///< GPS_VOLATILEPROPERTIESONLY
    ExtrinsicDelayed,  ///< GPS_EXTRINSICPROPERTIESONLY with GPS_DELAYCREATION
};

struct ParsingNameStoreChoice {
    u32 hr;                 ///< S_OK, or the HRESULT the open fails with
    ParsingNameStore kind;  ///< None unless hr is S_OK
};

[[nodiscard]] ParsingNameStoreChoice property_store_for_flags(
    u32 flags, ParsingNameItem item) noexcept;

}  // namespace vitreo::winapi::ole32
