// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file xml_writer.hpp
/// @brief XmlLite's IXmlWriter / IXmlWriterLite as a host engine.
///
/// Sources: Learn (IXmlWriter and IXmlWriterLite methods, XmlWriterProperty,
/// XmlStandalone, XmlConformanceLevel, the WR_E_* errors), the SDK
/// xmllite.idl, and for formatting, escaping, buffering, namespace prefix
/// generation, indentation, encoding fallbacks and error ordering the
/// Windows 11 recording tests/oracle_data/xmllite_probe{32,64}.expected
/// (SCENARIO / LITE / ENC / CP lines).

#include "winapi/system/xmllite/xml_reader.hpp"

#include <vitreo/common.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::xmllite {

/// ISequentialStream::Write.
using ByteSink = std::function<u32(const u8* data, u32 cb, u32* written)>;

struct WriterOutput {
    ByteSink sink;
    u32 codepage{65001};
    /// The encoding name written in the XML declaration.
    std::u16string declared_name{u"UTF-8"};
    /// Created for an encoding XmlLite does not know: writes fail with
    /// MX_E_ENCODING.
    bool bad_encoding{false};
};

/// CreateXmlReaderInputWithEncodingCodePage / ...Name and
/// CreateXmlWriterOutputWithEncodingCodePage / ...Name: every code page or
/// name is accepted at creation (S_OK, recorded); one XmlLite cannot
/// handle fails at the first Read (MX_E_ENCODINGSIGNATURE) or write
/// (MX_E_ENCODING).
[[nodiscard]] ReaderInput reader_input_for_codepage(ByteSource source, u32 codepage, bool hint, std::u16string base_uri);
[[nodiscard]] ReaderInput reader_input_for_name(ByteSource source, std::u16string_view name, bool hint,
                                                std::u16string base_uri);
[[nodiscard]] WriterOutput writer_output_for_codepage(ByteSink sink, u32 codepage);
[[nodiscard]] WriterOutput writer_output_for_name(ByteSink sink, std::u16string_view name);

/// A string argument that may be NULL.
struct WStr {
    bool null{true};
    std::u16string_view v;
    WStr() = default;
    WStr(std::nullptr_t) {}
    WStr(std::u16string_view s) : null(false), v(s) {}
    WStr(const char16_t* s) : null(s == nullptr), v(s ? std::u16string_view(s) : std::u16string_view()) {}
};

class WriterEngine {
public:
    explicit WriterEngine(bool lite = false);
    ~WriterEngine();
    WriterEngine(const WriterEngine&) = delete;
    WriterEngine& operator=(const WriterEngine&) = delete;

    [[nodiscard]] bool lite() const noexcept { return m_lite; }

    /// SetOutput: completes and flushes the current document, then starts a
    /// new one on @p output (none = SetOutput(NULL)).
    void set_output(std::optional<WriterOutput> output);
    [[nodiscard]] bool has_output() const noexcept { return m_output.has_value(); }

    u32 get_property(u32 property, i64* value) const;
    u32 set_property(u32 property, i64 value);

    u32 write_attributes(ReaderView* reader, bool write_defaults);
    u32 write_attribute_string(WStr prefix, WStr local, WStr ns, WStr value);
    u32 write_cdata(WStr text);
    u32 write_char_entity(char16_t ch);
    u32 write_chars(const char16_t* chars, u32 count);
    u32 write_comment(WStr text);
    u32 write_doc_type(WStr name, WStr public_id, WStr system_id, WStr subset);
    u32 write_element_string(WStr prefix, WStr local, WStr ns, WStr value);
    u32 write_end_document();
    u32 write_end_element();
    u32 write_entity_ref(WStr name);
    u32 write_full_end_element();
    u32 write_name(WStr name);
    u32 write_nm_token(WStr token);
    u32 write_node(ReaderView* reader, bool write_defaults);
    u32 write_node_shallow(ReaderView* reader, bool write_defaults);
    u32 write_processing_instruction(WStr name, WStr text);
    u32 write_qualified_name(WStr local, WStr ns);
    u32 write_raw(WStr data);
    u32 write_raw_chars(const char16_t* chars, u32 count);
    u32 write_start_document(u32 standalone);
    u32 write_start_element(WStr prefix, WStr local, WStr ns);
    u32 write_string(WStr text);
    u32 write_surrogate_char_entity(char16_t low, char16_t high);
    u32 write_whitespace(WStr text);
    u32 flush();

    // IXmlWriterLite's qualified-name forms.
    u32 lite_write_attribute_string(std::u16string_view qname, WStr value);
    u32 lite_write_element_string(std::u16string_view qname, WStr value);
    u32 lite_write_end_element(std::u16string_view qname);
    u32 lite_write_full_end_element(std::u16string_view qname);
    u32 lite_write_start_element(std::u16string_view qname);

    /// The final Release: completes the document unless the writer is in
    /// its error state, and writes what can be encoded.
    void finish();

    struct Impl;

private:
    bool m_lite;
    std::optional<WriterOutput> m_output;
    std::unique_ptr<Impl> m_impl;
};

} // namespace vitreo::winapi::xmllite
