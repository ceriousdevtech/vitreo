// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file xml_reader.hpp
/// @brief XmlLite's pull reader (IXmlReader) as a host engine.
///
/// The guest-facing object (xmllite.cpp) is a thin projection of this class:
/// every IXmlReader method has a method here with the same HRESULT contract,
/// so the behaviour can be tested against the Windows recording directly.
///
/// Contract sources: Learn (IXmlReader and its methods, XmlReaderProperty,
/// XmlNodeType, XmlReadState, XmlError), the SDK xmllite.idl (constants:
/// xmllite_sdk.inc) and, for everything Learn leaves open (node positions,
/// error positions, depth of end tags, whitespace nodes, lazy text values,
/// ReadValueChunk, encoding switching, entity and resolver behaviour), the
/// Windows 11 recording tests/oracle_data/xmllite_probe{32,64}.expected made
/// by tools/oracle_probe/xmllite_probe.c.

#include <vitreo/common.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::xmllite {

/// ISequentialStream::Read: fill @p buf with up to @p cb bytes, store the
/// count in @p got, return the HRESULT (S_OK, S_FALSE at the end, or a
/// failure).
using ByteSource = std::function<u32(u8* buf, u32 cb, u32* got)>;

/// What SetInput was given: a stream, optionally wrapped by
/// CreateXmlReaderInputWithEncoding{CodePage,Name}.
struct ReaderInput {
    ByteSource source;
    /// 0 = detect from the data; else the forced code page.
    u32 codepage{0};
    /// A forced code page that is only a hint (the declaration may switch it).
    bool hint{false};
    /// CreateXmlReaderInputWithEncodingName named an encoding XmlLite does
    /// not know: every Read fails with MX_E_ENCODINGSIGNATURE.
    bool bad_encoding{false};
    std::u16string base_uri;
};

/// IXmlResolver::ResolveUri. On S_OK an empty @p out means the resolver
/// returned a NULL input (the entity is then empty).
using Resolver = std::function<u32(std::u16string_view base, std::u16string_view public_id,
                                   std::u16string_view system_id, std::optional<ReaderInput>* out)>;

/// The reader-side calls IXmlWriter::WriteNode / WriteNodeShallow /
/// WriteAttributes make. Implemented by ReaderEngine and, for a reader the
/// guest implements itself, by guest calls.
class ReaderView {
public:
    virtual ~ReaderView() = default;
    virtual u32 read(u32* type) = 0;
    virtual u32 node_type(u32* type) = 0;
    virtual u32 prefix(std::u16string* out) = 0;
    virtual u32 local_name(std::u16string* out) = 0;
    virtual u32 namespace_uri(std::u16string* out) = 0;
    virtual u32 qualified_name(std::u16string* out) = 0;
    virtual u32 value(std::u16string* out) = 0;
    virtual bool is_empty_element() = 0;
    virtual bool is_default() = 0;
    virtual u32 move_to_first_attribute() = 0;
    virtual u32 move_to_next_attribute() = 0;
    virtual u32 move_to_element() = 0;
    virtual u32 depth(u32* out) = 0;
};

class ReaderEngine final : public ReaderView {
public:
    ReaderEngine();
    ~ReaderEngine() override;
    ReaderEngine(const ReaderEngine&) = delete;
    ReaderEngine& operator=(const ReaderEngine&) = delete;

    /// SetInput with a stream (or input object); resets the parse.
    void set_input(ReaderInput input);
    /// SetInput(NULL).
    void clear_input();
    [[nodiscard]] bool has_input() const noexcept;

    /// The numeric properties (MultiLanguage and XmlResolver are interface
    /// pointers the COM object keeps; it passes them through here).
    u32 get_property(u32 property, i64* value) const;
    u32 set_property(u32 property, i64 value);
    void set_resolver(Resolver resolver) { m_resolver = std::move(resolver); }

    u32 read(u32* type) override;
    u32 node_type(u32* type) override;
    u32 move_to_first_attribute() override;
    u32 move_to_next_attribute() override;
    u32 move_to_attribute_by_name(std::u16string_view local, std::u16string_view ns);
    u32 move_to_element() override;

    /// String getters: on success @p out holds the string. The HRESULT
    /// follows the recording (S_OK; GetValue fails in the error state and
    /// when a lazily scanned text value turns out malformed).
    u32 get_prefix(std::u16string_view* out);
    u32 get_local_name(std::u16string_view* out);
    u32 get_qualified_name(std::u16string_view* out);
    u32 get_namespace_uri(std::u16string_view* out);
    u32 get_value(std::u16string_view* out);
    u32 get_base_uri(std::u16string_view* out);
    /// ReadValueChunk. @p buffer may be null only when @p capacity is 0.
    u32 read_value_chunk(char16_t* buffer, u32 capacity, u32* read, bool* wrote_read);

    bool is_default() override;
    bool is_empty_element() override;
    u32 line_number(u32* out);
    u32 line_position(u32* out);
    u32 attribute_count(u32* out);
    u32 depth(u32* out) override;
    bool is_eof() const;
    /// ReadState is XmlReadState_Error.
    [[nodiscard]] bool in_error_state() const;

    // ReaderView string forms.
    u32 prefix(std::u16string* out) override;
    u32 local_name(std::u16string* out) override;
    u32 namespace_uri(std::u16string* out) override;
    u32 qualified_name(std::u16string* out) override;
    u32 value(std::u16string* out) override;

    /// Identifies the current node and attribute, so the COM layer can keep
    /// returned string pointers stable until the next Read.
    [[nodiscard]] u64 node_serial() const noexcept { return m_serial; }
    [[nodiscard]] i32 attribute_index() const noexcept { return m_attr; }

    struct Impl;

private:
    std::unique_ptr<Impl> m_impl;
    Resolver m_resolver;
    u64 m_serial{0};
    i32 m_attr{-1};
};

} // namespace vitreo::winapi::xmllite
