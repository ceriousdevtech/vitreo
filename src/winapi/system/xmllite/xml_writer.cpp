// SPDX-License-Identifier: LGPL-2.1-only
/// @file xml_writer.cpp
/// @brief XmlLite IXmlWriter engine. Comments name the recorded scenario
/// (xmllite_probe{32,64}.expected) a rule comes from.

#include "winapi/system/xmllite/xml_writer.hpp"

#include "winapi/system/xmllite/xml_codec.hpp"
#include "winapi/system/xmllite/xmllite_constants.hpp"

#include <algorithm>
#include <memory>

namespace vitreo::winapi::xmllite {

namespace {

constexpr char16_t kXmlNs[] = u"http://www.w3.org/XML/1998/namespace";
constexpr char16_t kXmlnsNs[] = u"http://www.w3.org/2000/xmlns/";

enum class Doc { Start, Prolog, InRoot, AfterRoot, Ended };

struct NsEntry {
    std::optional<std::u16string> prefix;  ///< nullopt: an element's marker
    std::u16string uri;
    usize element{0};                      ///< element stack index that owns it
};

struct Element {
    std::u16string qname;
    std::u16string ns;
    std::u16string prefix;
    usize ns_mark{0};
    bool mixed{false};
    bool indented_child{false};
    std::vector<std::pair<std::u16string, std::u16string>> auto_decls;  // creation order
    std::vector<std::pair<std::u16string, std::u16string>> attr_names;  // (ns, local)
    std::vector<std::u16string> explicit_decls;
};

std::u16string hex_upper(u32 v) {
    static constexpr char16_t kDigits[] = u"0123456789ABCDEF";
    std::u16string s;
    do {
        s.insert(s.begin(), kDigits[v & 0xF]);
        v >>= 4;
    } while (v);
    return s;
}

} // namespace

struct WriterEngine::Impl {
    WriterEngine* owner{nullptr};

    // Properties (defaults measured: SCENARIO [defaults]).
    bool indent{false};
    bool bom{true};
    bool omit_decl{false};
    i64 conformance{XmlConformanceLevel_Document};
    bool compact{false};

    // Document state.
    Doc doc{Doc::Start};
    i64 effective{XmlConformanceLevel_Document};
    bool sticky{false};
    bool written_any{false};
    bool start_tag_open{false};
    bool seen_doctype{false};
    std::vector<Element> stack;
    std::vector<NsEntry> ns;

    std::u16string pending;
    bool bom_due{true};

    // ------------------------------------------------------------ output
    void emit(std::u16string_view s) {
        pending.append(s);
        written_any = true;
    }

    bool encodable(u32 cp) const {
        const u32 page = owner->m_output ? owner->m_output->codepage : kCpUtf8;
        if (page == kCpUtf8 || page == kCpUtf16 || page == kCpUcs4) return true;
        if (cp >= 0x10000) return false;
        return encode_single_byte(page, static_cast<char16_t>(cp)).has_value();
    }

    /// Encode @p text into bytes. On an unencodable character returns false
    /// with @p bytes holding the prefix before it.
    bool encode(std::u16string_view text, std::vector<u8>* bytes) const {
        const u32 page = owner->m_output->codepage;
        for (usize i = 0; i < text.size(); ++i) {
            u32 c = text[i];
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size()) {
                c = 0x10000 + ((c - 0xD800) << 10) + (text[i + 1] - 0xDC00u);
                ++i;
            }
            if (page == kCpUtf8) {
                if (c < 0x80) bytes->push_back(static_cast<u8>(c));
                else if (c < 0x800) {
                    bytes->push_back(static_cast<u8>(0xC0 | (c >> 6)));
                    bytes->push_back(static_cast<u8>(0x80 | (c & 0x3F)));
                } else if (c < 0x10000) {
                    bytes->push_back(static_cast<u8>(0xE0 | (c >> 12)));
                    bytes->push_back(static_cast<u8>(0x80 | ((c >> 6) & 0x3F)));
                    bytes->push_back(static_cast<u8>(0x80 | (c & 0x3F)));
                } else {
                    bytes->push_back(static_cast<u8>(0xF0 | (c >> 18)));
                    bytes->push_back(static_cast<u8>(0x80 | ((c >> 12) & 0x3F)));
                    bytes->push_back(static_cast<u8>(0x80 | ((c >> 6) & 0x3F)));
                    bytes->push_back(static_cast<u8>(0x80 | (c & 0x3F)));
                }
            } else if (page == kCpUtf16) {
                auto unit = [&](u32 u) {
                    bytes->push_back(static_cast<u8>(u));
                    bytes->push_back(static_cast<u8>(u >> 8));
                };
                if (c >= 0x10000) {
                    unit(0xD800 + ((c - 0x10000) >> 10));
                    unit(0xDC00 + ((c - 0x10000) & 0x3FF));
                } else {
                    unit(c);
                }
            } else if (page == kCpUcs4) {
                for (u32 k = 0; k < 4; ++k) bytes->push_back(static_cast<u8>(c >> (8 * k)));
            } else {
                if (c >= 0x10000) return false;
                const auto b = encode_single_byte(page, static_cast<char16_t>(c));
                if (!b) return false;
                bytes->push_back(*b);
            }
        }
        return true;
    }

    /// Flush: encode everything pending and hand it to the stream. A
    /// character the encoding cannot carry outside an escapable context
    /// fails the flush with E_FAIL and nothing is written; the final
    /// release writes the part before it (enc_cp1252).
    u32 flush(bool releasing) {
        if (!owner->m_output || pending.empty()) return S_OK;
        std::vector<u8> bytes;
        const u32 page = owner->m_output->codepage;
        if (bom_due && bom && (page == kCpUtf16 || page == kCpUcs4)) {
            if (page == kCpUtf16) bytes = {0xFF, 0xFE};
            else bytes = {0xFF, 0xFE, 0x00, 0x00};
        }
        const bool ok = encode(pending, &bytes);
        if (!ok && !releasing) return E_FAIL;
        bom_due = false;
        pending.clear();
        if (bytes.empty()) return S_OK;
        u32 written = 0;
        const u32 hr = owner->m_output->sink(bytes.data(), static_cast<u32>(bytes.size()), &written);
        if (!ok) return E_FAIL;
        return static_cast<i32>(hr) < 0 ? hr : S_OK;
    }

    // ------------------------------------------------------------- state
    u32 invalid() {
        sticky = true;
        return WR_E_INVALIDACTION;
    }

    /// The checks every write makes after validating its arguments.
    u32 common() {
        if (!owner->m_output) return E_UNEXPECTED;  // no_output, output_null
        if (owner->m_output->bad_encoding) return MX_E_ENCODING;  // enc_bad_name
        if (sticky) return WR_E_INVALIDACTION;  // errors_sequence
        if (doc == Doc::Ended) return invalid();  // granularity
        return S_OK;
    }

    void lock_conformance() {
        if (doc == Doc::Start && !written_any) effective = conformance;
    }

    bool fragment() const { return effective == XmlConformanceLevel_Fragment; }

    /// Text-like content: at the top level only a fragment allows it.
    u32 begin_content() {
        if (u32 hr = common()) return hr;
        lock_conformance();
        if (stack.empty()) {
            if (effective == XmlConformanceLevel_Auto) effective = XmlConformanceLevel_Fragment;
            if (!fragment()) return invalid();  // document_level, auto_startdoc_then_text
        }
        close_start_tag();
        if (!stack.empty()) stack.back().mixed = true;
        if (doc == Doc::Start) doc = Doc::Prolog;
        return S_OK;
    }

    void newline_indent(usize depth) {
        emit(u"\r\n");
        for (usize i = 0; i < depth; ++i) emit(u"  ");
    }

    /// Indentation before an element, comment, PI or DOCTYPE (indent,
    /// indent_top, indent_nested_empty).
    void before_markup() {
        if (!indent) return;
        if (stack.empty()) {
            if (written_any) emit(u"\r\n");
            return;
        }
        Element& parent = stack.back();
        if (parent.mixed) return;
        parent.indented_child = true;
        newline_indent(stack.size());
    }

    void close_start_tag() {
        if (!start_tag_open) return;
        write_auto_decls();
        emit(u">");
        start_tag_open = false;
    }

    void write_auto_decls() {
        Element& el = stack.back();
        for (auto it = el.auto_decls.rbegin(); it != el.auto_decls.rend(); ++it) {
            if (it->first.empty()) {
                if (std::find(el.explicit_decls.begin(), el.explicit_decls.end(), std::u16string()) !=
                    el.explicit_decls.end())
                    continue;
                emit(u" xmlns=\"");
            } else {
                if (std::find(el.explicit_decls.begin(), el.explicit_decls.end(), it->first) != el.explicit_decls.end())
                    continue;
                emit(u" xmlns:");
                emit(it->first);
                emit(u"=\"");
            }
            std::u16string esc;
            (void)escape_attr(it->second, &esc);
            emit(esc);
            emit(u"\"");
        }
    }

    // --------------------------------------------------------- namespaces
    const std::u16string* uri_for_prefix(std::u16string_view prefix) const {
        if (prefix == u"xml") {
            static const std::u16string x(kXmlNs);
            return &x;
        }
        if (prefix == u"xmlns") {
            static const std::u16string x(kXmlnsNs);
            return &x;
        }
        for (auto it = ns.rbegin(); it != ns.rend(); ++it)
            if (it->prefix && *it->prefix == prefix) return &it->uri;
        if (prefix.empty()) {
            static const std::u16string none;
            return &none;
        }
        return nullptr;
    }

    /// The innermost visible binding of @p uri (prefixed only when @p
    /// prefixed_only), or nullptr.
    const NsEntry* binding_for_uri(std::u16string_view uri, bool prefixed_only) const {
        for (auto it = ns.rbegin(); it != ns.rend(); ++it) {
            if (!it->prefix || it->uri != uri) continue;
            if (prefixed_only && it->prefix->empty()) continue;
            const std::u16string* visible = uri_for_prefix(*it->prefix);
            if (visible && *visible == uri) return &*it;
        }
        return nullptr;
    }

    /// p<N>, N the namespace stack size, multiplied by ten while taken
    /// (auto_prefix, prefix_s1..s10).
    std::u16string generate_prefix() const {
        u64 n = ns.size();
        if (n == 0) n = 1;
        for (;;) {
            std::u16string name = u"p";
            for (char c : std::to_string(n)) name.push_back(static_cast<char16_t>(c));
            if (!uri_for_prefix(name)) return name;
            n *= 10;
        }
    }

    bool bound_on_current(std::u16string_view prefix, std::u16string* uri) const {
        const usize cur = stack.size() - 1;
        for (auto it = ns.rbegin(); it != ns.rend(); ++it) {
            if (it->element != cur) break;
            if (it->prefix && *it->prefix == prefix) {
                *uri = it->uri;
                return true;
            }
        }
        return false;
    }

    void declare(std::u16string prefix, std::u16string uri) {
        stack.back().auto_decls.emplace_back(prefix, uri);
        ns.push_back(NsEntry{std::move(prefix), std::move(uri), stack.size() - 1});
    }

    // ---------------------------------------------------------- escaping
    /// Validate and append one code point of @p s at @p i (advancing past a
    /// surrogate pair). Errors: XMLCHARACTER, INVALIDSURROGATEPAIR.
    static u32 next_cp(std::u16string_view s, usize* i, u32* cp) {
        const u32 c = s[*i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (*i + 1 >= s.size() || s[*i + 1] < 0xDC00 || s[*i + 1] > 0xDFFF) return WR_E_INVALIDSURROGATEPAIR;
            *cp = 0x10000 + ((c - 0xD800) << 10) + (s[*i + 1] - 0xDC00u);
            *i += 2;
            return S_OK;
        }
        if (c >= 0xDC00 && c <= 0xDFFF) return WR_E_INVALIDSURROGATEPAIR;  // nulls: "\xDE00"
        if (!is_xml_char(c)) return WC_E_XMLCHARACTER;
        *cp = c;
        *i += 1;
        return S_OK;
    }

    void append_cp(std::u16string* out, u32 cp) {
        if (cp >= 0x10000) {
            out->push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
            out->push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
        } else {
            out->push_back(static_cast<char16_t>(cp));
        }
    }

    void char_ref(std::u16string* out, u32 cp) {
        out->append(u"&#x");
        out->append(hex_upper(cp));
        out->push_back(u';');
    }

    /// Element text: < & > escaped, newlines as \r\n, unencodable
    /// characters as references. The output up to an invalid character is
    /// kept (attr_specials shows the partial attribute).
    u32 escape_text(std::u16string_view s, std::u16string* out) {
        for (usize i = 0; i < s.size();) {
            if (s[i] == u'\r') {
                out->append(u"\r\n");
                i += (i + 1 < s.size() && s[i + 1] == u'\n') ? 2 : 1;
                continue;
            }
            if (s[i] == u'\n') {
                out->append(u"\r\n");
                ++i;
                continue;
            }
            u32 cp = 0;
            if (u32 hr = next_cp(s, &i, &cp)) return hr;
            if (cp == '<') out->append(u"&lt;");
            else if (cp == '&') out->append(u"&amp;");
            else if (cp == '>') out->append(u"&gt;");
            else if (!encodable(cp)) char_ref(out, cp);
            else append_cp(out, cp);
        }
        return S_OK;
    }

    u32 escape_attr(std::u16string_view s, std::u16string* out) {
        for (usize i = 0; i < s.size();) {
            u32 cp = 0;
            if (u32 hr = next_cp(s, &i, &cp)) return hr;
            switch (cp) {
                case '<': out->append(u"&lt;"); break;
                case '&': out->append(u"&amp;"); break;
                case '"': out->append(u"&quot;"); break;
                case '\t': out->append(u"&#x9;"); break;
                case '\n': out->append(u"&#xA;"); break;
                case '\r': out->append(u"&#xD;"); break;
                default:
                    if (!encodable(cp)) char_ref(out, cp);
                    else append_cp(out, cp);
            }
        }
        return S_OK;
    }

    /// Text that cannot use references (comments, PIs): validated and
    /// newline-normalized; the encoding check happens at Flush.
    u32 plain(std::u16string_view s, std::u16string* out) {
        for (usize i = 0; i < s.size();) {
            if (s[i] == u'\r') {
                out->append(u"\r\n");
                i += (i + 1 < s.size() && s[i + 1] == u'\n') ? 2 : 1;
                continue;
            }
            if (s[i] == u'\n') {
                out->append(u"\r\n");
                ++i;
                continue;
            }
            u32 cp = 0;
            if (u32 hr = next_cp(s, &i, &cp)) return hr;
            append_cp(out, cp);
        }
        return S_OK;
    }

    /// Stream @p esc then report @p hr (partial output is kept).
    u32 emit_then(const std::u16string& esc, u32 hr) {
        emit(esc);
        return hr;
    }

    // ----------------------------------------------------------- methods
    u32 start_element(WStr prefix, WStr local, WStr nsuri, bool lite_mode, std::u16string_view lite_qname) {
        if (!lite_mode) {
            if (local.null) return E_INVALIDARG;  // errors_sequence op14
            if (!is_name(local.v, true)) return WC_E_NAMECHARACTER;  // "1bad"
            if (!prefix.null && !prefix.v.empty() && !is_name(prefix.v, true)) return WC_E_NAMECHARACTER;
        }
        if (u32 hr = common()) return hr;
        lock_conformance();
        if (stack.empty()) {
            if (doc == Doc::AfterRoot) {
                if (effective == XmlConformanceLevel_Auto) effective = XmlConformanceLevel_Fragment;
                if (!fragment()) return invalid();  // auto_two_roots
            }
        }
        Element el;
        std::u16string pfx;
        bool declare_own = false;
        std::u16string own_uri;
        if (lite_mode) {
            el.qname.assign(lite_qname);
        } else {
            const std::u16string_view P = prefix.null ? std::u16string_view() : prefix.v;
            if (nsuri.null) {
                if (!P.empty()) {
                    const std::u16string* u = uri_for_prefix(P);
                    if (!u || u->empty()) return WR_E_NSPREFIXWITHEMPTYNSURI;  // errors_ns op0
                    el.ns = *u;
                } else {
                    el.ns = *uri_for_prefix(u"");
                }
                pfx.assign(P);
            } else if (nsuri.v.empty()) {
                if (!P.empty()) return WR_E_NSPREFIXWITHEMPTYNSURI;
                if (!uri_for_prefix(u"")->empty()) {
                    declare_own = true;  // <b xmlns=""> (default_ns_attrs)
                }
            } else {
                const std::u16string N(nsuri.v);
                if (P == u"xmlns") return WR_E_XMLNSPREFIXDECLARATION;
                if (P == u"xml") {
                    if (N != kXmlNs) return WR_E_XMLPREFIXDECLARATION;
                    pfx = u"xml";
                } else {
                    if (N == kXmlNs) return WR_E_XMLURIDECLARATION;
                    if (N == kXmlnsNs) return WR_E_XMLNSURIDECLARATION;
                    if (prefix.null) {
                        if (const NsEntry* b = binding_for_uri(N, false)) {
                            pfx = *b->prefix;  // <p:f />, <p1:c />
                        } else {
                            declare_own = true;
                        }
                    } else {
                        pfx.assign(P);
                        const std::u16string* u = uri_for_prefix(P);
                        if (!u || *u != N) declare_own = true;
                    }
                }
                el.ns = N;
                own_uri = N;
            }
            el.prefix = pfx;
            el.qname = pfx.empty() ? std::u16string(local.v) : pfx + u":" + std::u16string(local.v);
        }
        close_start_tag();
        before_markup();
        if (!stack.empty()) el.mixed = stack.back().mixed;
        el.ns_mark = ns.size();
        stack.push_back(std::move(el));
        if (!lite_mode && declare_own) {
            declare(stack.back().prefix, own_uri);
        } else {
            ns.push_back(NsEntry{std::nullopt, {}, stack.size() - 1});
        }
        emit(u"<");
        emit(stack.back().qname);
        start_tag_open = true;
        doc = Doc::InRoot;
        return S_OK;
    }

    u32 end_element(bool full, bool lite_mode, std::u16string_view lite_qname) {
        if (stack.empty()) return E_INVALIDARG;  // errors_sequence op0, auto_two_roots
        if (u32 hr = common()) return hr;
        Element& el = stack.back();
        const std::u16string qname = lite_mode ? std::u16string(lite_qname) : el.qname;
        if (start_tag_open) {
            write_auto_decls();
            start_tag_open = false;
            if (full) {
                emit(u"></");
                emit(qname);
                emit(u">");
            } else {
                emit(compact ? u"/>" : u" />");
            }
        } else {
            if (indent && el.indented_child && !el.mixed) newline_indent(stack.size() - 1);
            emit(u"</");
            emit(qname);
            emit(u">");
        }
        ns.resize(el.ns_mark);
        stack.pop_back();
        if (stack.empty()) doc = Doc::AfterRoot;
        return S_OK;
    }

    u32 attribute(WStr prefix, WStr local, WStr nsuri, WStr value) {
        if (local.null) return E_INVALIDARG;  // nulls op2
        if (!is_name(local.v, true)) return WC_E_NAMECHARACTER;  // attr_specials "1z"
        if (!prefix.null && !prefix.v.empty() && !is_name(prefix.v, true)) return WC_E_NAMECHARACTER;
        if (u32 hr = common()) return hr;
        if (!start_tag_open) return invalid();
        Element& el = stack.back();
        const std::u16string_view P = prefix.null ? std::u16string_view() : prefix.v;
        const std::u16string L(local.v);
        const std::u16string V(value.null ? std::u16string_view() : value.v);
        const bool ns_attr_ns = !nsuri.null && nsuri.v == kXmlnsNs;
        std::u16string qname;
        std::u16string attr_ns;
        const bool is_decl = P == u"xmlns" || (P.empty() && L == u"xmlns") || ns_attr_ns;
        if (is_decl) {
            // A namespace declaration written by the caller.
            const std::u16string dp = (P == u"xmlns") ? L : (L == u"xmlns" ? std::u16string() : L);
            if (dp == u"xmlns") return WR_E_XMLNSPREFIXDECLARATION;  // errors_ns op3
            if (dp == u"xml" && V != kXmlNs) return WR_E_XMLPREFIXDECLARATION;  // op4
            if (dp != u"xml" && V == kXmlNs) return WR_E_XMLURIDECLARATION;  // op5
            if (V == kXmlnsNs) return WR_E_XMLNSURIDECLARATION;  // op6
            if (!dp.empty() && V.empty()) return WR_E_NSPREFIXWITHEMPTYNSURI;
            if (std::find(el.explicit_decls.begin(), el.explicit_decls.end(), dp) != el.explicit_decls.end())
                return WR_E_DUPLICATEATTRIBUTE;
            if (dp == el.prefix && V != el.ns) return WR_E_NSPREFIXDECLARED;  // ns_default_attr op1
            std::u16string existing;
            if (bound_on_current(dp, &existing)) {
                if (existing != V) return WR_E_NSPREFIXDECLARED;
            } else {
                ns.push_back(NsEntry{dp, V, stack.size() - 1});
            }
            el.explicit_decls.push_back(dp);
            qname = dp.empty() ? std::u16string(u"xmlns") : u"xmlns:" + dp;
        } else if (P == u"xml") {
            if (!nsuri.null && !nsuri.v.empty() && nsuri.v != kXmlNs) return WR_E_XMLPREFIXDECLARATION;
            if (L == u"space" && V != u"default" && V != u"preserve") return WR_E_INVALIDXMLSPACE;  // op9
            qname = u"xml:" + L;
            attr_ns = kXmlNs;
        } else if (nsuri.null || nsuri.v.empty()) {
            if (P.empty()) {
                qname = L;
            } else {
                const std::u16string* u = uri_for_prefix(P);
                if (!u || u->empty()) return WR_E_NSPREFIXWITHEMPTYNSURI;
                qname = std::u16string(P) + u":" + L;
                attr_ns = *u;
            }
        } else {
            const std::u16string N(nsuri.v);
            if (N == kXmlNs) {
                qname = u"xml:" + L;
                attr_ns = N;
            } else {
                std::u16string use;
                if (P.empty()) {
                    if (const NsEntry* b = binding_for_uri(N, true)) {
                        use = *b->prefix;
                        if (b->element != stack.size() - 1) ns.push_back(NsEntry{use, N, stack.size() - 1});
                    } else {
                        use = generate_prefix();
                        declare(use, N);
                    }
                } else {
                    const std::u16string* u = uri_for_prefix(P);
                    std::u16string here_uri;
                    const bool on_current = bound_on_current(P, &here_uri);
                    if (u && *u == N) {
                        use.assign(P);
                        if (!on_current) ns.push_back(NsEntry{use, N, stack.size() - 1});
                    } else if ((on_current && here_uri != N) || (P == el.prefix && el.ns != N)) {
                        use = generate_prefix();  // errors_ns p1, auto_prefix p8, prefix_s10
                        declare(use, N);
                    } else {
                        use.assign(P);
                        declare(use, N);
                    }
                }
                qname = use + u":" + L;
                attr_ns = N;
            }
        }
        if (!is_decl) {
            for (const auto& [ans, aloc] : el.attr_names)
                if (ans == attr_ns && aloc == L) return WR_E_DUPLICATEATTRIBUTE;  // errors_ns op8
            el.attr_names.emplace_back(attr_ns, L);
        }
        return write_attr_text(qname, V);
    }

    u32 write_attr_text(std::u16string_view qname, std::u16string_view value) {
        emit(u" ");
        emit(qname);
        emit(u"=\"");
        std::u16string esc;
        if (u32 hr = escape_attr(value, &esc)) return emit_then(esc, hr);
        emit(esc);
        emit(u"\"");
        return S_OK;
    }

    u32 start_document(u32 standalone, bool from_pi, std::u16string_view pi_text) {
        if (!from_pi && standalone > XmlStandalone_No) return E_INVALIDARG;
        if (u32 hr = common()) return hr;
        lock_conformance();
        if (written_any || doc != Doc::Start || fragment()) return invalid();  // errors_sequence op2, fragment op6
        effective = XmlConformanceLevel_Document;
        doc = Doc::Prolog;
        if (from_pi) {
            emit(u"<?xml");
            if (!pi_text.empty()) {
                emit(u" ");
                emit(pi_text);
            }
            emit(u"?>");
            return S_OK;
        }
        if (omit_decl) return S_OK;
        emit(u"<?xml version=\"1.0\" encoding=\"");
        emit(owner->m_output->declared_name);
        emit(u"\"");
        if (standalone == XmlStandalone_Yes) emit(u" standalone=\"yes\"");
        else if (standalone == XmlStandalone_No) emit(u" standalone=\"no\"");
        emit(u"?>");
        return S_OK;
    }

    u32 end_document() {
        if (u32 hr = common()) return hr;
        while (!stack.empty()) end_element(false, owner->m_lite, stack.back().qname);
        doc = Doc::Ended;
        return S_OK;
    }

    /// Comment / PI / DOCTYPE at any level (markup that indents).
    u32 begin_markup() {
        if (u32 hr = common()) return hr;
        lock_conformance();
        close_start_tag();
        before_markup();
        if (doc == Doc::Start) doc = Doc::Prolog;
        return S_OK;
    }

    void reset_document() {
        doc = Doc::Start;
        effective = conformance;
        sticky = false;
        written_any = false;
        start_tag_open = false;
        seen_doctype = false;
        stack.clear();
        ns.clear();
        pending.clear();
        bom_due = true;
    }

    /// Completing the document for SetOutput / Release.
    void complete(bool releasing) {
        if (!owner->m_output) return;
        if (!sticky && !owner->m_output->bad_encoding)
            while (!stack.empty()) end_element(false, owner->m_lite, stack.back().qname);
        (void)flush(releasing);
    }

    u32 copy_attributes(ReaderView* r, bool defaults) {
        u32 type = 0;
        r->node_type(&type);
        u32 hr = (type == XmlNodeType_Attribute) ? S_OK : r->move_to_first_attribute();
        if (hr != S_OK) return S_OK;
        do {
            if (!defaults && r->is_default()) {
                hr = r->move_to_next_attribute();
                continue;
            }
            std::u16string p, l, n, v;
            r->prefix(&p);
            r->local_name(&l);
            r->namespace_uri(&n);
            r->value(&v);
            if (u32 e = attribute(WStr(p), WStr(l), n.empty() ? WStr() : WStr(n), WStr(v))) {
                r->move_to_element();
                return e;
            }
            hr = r->move_to_next_attribute();
        } while (hr == S_OK);
        r->move_to_element();
        return S_OK;
    }

    /// One node from the reader (WriteNodeShallow; also each step of
    /// WriteNode).
    u32 copy_node(ReaderView* r, bool defaults, u32 type) {
        std::u16string p, l, n, v;
        switch (type) {
            case XmlNodeType_Element: {
                r->prefix(&p);
                r->local_name(&l);
                r->namespace_uri(&n);
                if (u32 hr = start_element(WStr(p), WStr(l), WStr(n), false, {})) return hr;
                if (u32 hr = copy_attributes(r, defaults)) return hr;
                if (r->is_empty_element()) return end_element(false, false, {});
                return S_OK;
            }
            case XmlNodeType_EndElement: return end_element(true, false, {});
            case XmlNodeType_Text: r->value(&v); return owner->write_string(WStr(v));
            case XmlNodeType_Whitespace: r->value(&v); return owner->write_whitespace(WStr(v));
            case XmlNodeType_CDATA: r->value(&v); return owner->write_cdata(WStr(v));
            case XmlNodeType_Comment: r->value(&v); return owner->write_comment(WStr(v));
            case XmlNodeType_ProcessingInstruction:
                r->local_name(&l);
                r->value(&v);
                return owner->write_processing_instruction(WStr(l), WStr(v));
            case XmlNodeType_DocumentType: {
                r->local_name(&l);
                r->value(&v);
                std::u16string pub, sys;
                bool have_pub = false, have_sys = false;
                if (r->move_to_first_attribute() == S_OK) {
                    do {
                        std::u16string an, av;
                        r->local_name(&an);
                        r->value(&av);
                        if (an == u"PUBLIC") { pub = av; have_pub = true; }
                        if (an == u"SYSTEM") { sys = av; have_sys = true; }
                    } while (r->move_to_next_attribute() == S_OK);
                    r->move_to_element();
                }
                return owner->write_doc_type(WStr(l), have_pub ? WStr(pub) : WStr(), have_sys ? WStr(sys) : WStr(),
                                             v.empty() ? WStr() : WStr(v));
            }
            case XmlNodeType_XmlDeclaration: {
                u32 standalone = XmlStandalone_Omit;
                if (r->move_to_first_attribute() == S_OK) {
                    do {
                        std::u16string an, av;
                        r->local_name(&an);
                        r->value(&av);
                        if (an == u"standalone") standalone = av == u"yes" ? XmlStandalone_Yes : XmlStandalone_No;
                    } while (r->move_to_next_attribute() == S_OK);
                    r->move_to_element();
                }
                return owner->write_start_document(standalone);
            }
            case XmlNodeType_Attribute: return copy_attributes(r, defaults);
            default: return S_OK;
        }
    }
};

// ===================================================================== API

ReaderInput reader_input_for_codepage(ByteSource source, u32 codepage, bool hint, std::u16string base_uri) {
    ReaderInput in;
    in.source = std::move(source);
    in.hint = hint;
    in.base_uri = std::move(base_uri);
    if (reader_supports_codepage(codepage)) in.codepage = codepage;
    else in.bad_encoding = true;
    return in;
}

ReaderInput reader_input_for_name(ByteSource source, std::u16string_view name, bool hint, std::u16string base_uri) {
    ReaderInput in;
    in.source = std::move(source);
    in.hint = hint;
    in.base_uri = std::move(base_uri);
    if (const auto cp = reader_codepage_for_name(name)) in.codepage = *cp;
    else in.bad_encoding = true;
    return in;
}

WriterOutput writer_output_for_codepage(ByteSink sink, u32 codepage) {
    WriterOutput out;
    out.sink = std::move(sink);
    if (writer_supports_codepage(codepage)) {
        out.codepage = codepage;
        out.declared_name = declared_name_for_codepage(codepage);
    } else {
        out.bad_encoding = true;
    }
    return out;
}

WriterOutput writer_output_for_name(ByteSink sink, std::u16string_view name) {
    WriterOutput out;
    out.sink = std::move(sink);
    const auto cp = codepage_for_name(name);
    if (cp && writer_supports_codepage(*cp)) {
        out.codepage = *cp;
        out.declared_name = std::u16string(name);
    } else {
        out.bad_encoding = true;
    }
    return out;
}

WriterEngine::WriterEngine(bool lite) : m_lite(lite), m_impl(std::make_unique<Impl>()) { m_impl->owner = this; }
WriterEngine::~WriterEngine() = default;

void WriterEngine::set_output(std::optional<WriterOutput> output) {
    m_impl->complete(true);
    m_output = std::move(output);
    m_impl->reset_document();
}

u32 WriterEngine::get_property(u32 property, i64* value) const {
    const Impl& d = *m_impl;
    switch (property) {
        case XmlWriterProperty_MultiLanguage: *value = 0; return S_OK;
        case XmlWriterProperty_Indent: *value = d.indent; return S_OK;
        case XmlWriterProperty_ByteOrderMark: *value = d.bom; return S_OK;
        case XmlWriterProperty_OmitXmlDeclaration: *value = d.omit_decl; return S_OK;
        case XmlWriterProperty_ConformanceLevel: *value = d.conformance; return S_OK;
        case XmlWriterProperty_CompactEmptyElement: *value = d.compact; return S_OK;
        default: return E_NOTIMPL;
    }
}

u32 WriterEngine::set_property(u32 property, i64 value) {
    Impl& d = *m_impl;
    if (property > XmlWriterProperty_CompactEmptyElement) return E_NOTIMPL;
    if (d.written_any) return E_ACCESSDENIED;  // props_after_output
    switch (property) {
        case XmlWriterProperty_Indent: d.indent = value != 0; break;
        case XmlWriterProperty_ByteOrderMark: d.bom = value != 0; break;
        case XmlWriterProperty_OmitXmlDeclaration: d.omit_decl = value != 0; break;
        case XmlWriterProperty_ConformanceLevel:
            if (value < 0 || value > XmlConformanceLevel_Document) return E_INVALIDARG;
            d.conformance = value;
            d.effective = value;
            break;
        case XmlWriterProperty_CompactEmptyElement: d.compact = value != 0; break;
        default: break;  // MultiLanguage: kept by the COM object
    }
    return S_OK;
}

u32 WriterEngine::write_attributes(ReaderView* reader, bool write_defaults) {
    if (!reader) return E_INVALIDARG;
    if (u32 hr = m_impl->common()) return hr;
    return m_impl->copy_attributes(reader, write_defaults);
}

u32 WriterEngine::write_attribute_string(WStr prefix, WStr local, WStr ns, WStr value) {
    return m_impl->attribute(prefix, local, ns, value);
}

u32 WriterEngine::write_cdata(WStr text) {
    Impl& d = *m_impl;
    if (u32 hr = d.begin_content()) return hr;
    std::u16string out = u"<![CDATA[";
    const std::u16string_view s = text.null ? std::u16string_view() : text.v;
    for (usize i = 0; i < s.size();) {
        if (s.substr(i, 3) == u"]]>") {
            out.append(u"]]]]><![CDATA[>");  // simple: "c]]>d"
            i += 3;
            continue;
        }
        if (s[i] == u'\r' || s[i] == u'\n') {
            out.append(u"\r\n");
            i += (s[i] == u'\r' && i + 1 < s.size() && s[i + 1] == u'\n') ? 2 : 1;
            continue;
        }
        u32 cp = 0;
        if (u32 hr = d.next_cp(s, &i, &cp)) return d.emit_then(out, hr);
        if (!d.encodable(cp)) {
            out.append(u"]]>");
            d.char_ref(&out, cp);
            out.append(u"<![CDATA[");  // enc_cp1252
        } else {
            d.append_cp(&out, cp);
        }
    }
    out.append(u"]]>");
    d.emit(out);
    return S_OK;
}

u32 WriterEngine::write_char_entity(char16_t ch) {
    Impl& d = *m_impl;
    if ((ch >= 0xD800 && ch <= 0xDFFF) || !is_xml_char(ch)) return WC_E_XMLCHARACTER;  // nulls op20, op21
    if (u32 hr = d.begin_content()) return hr;
    std::u16string out;
    d.char_ref(&out, ch);
    d.emit(out);
    return S_OK;
}

u32 WriterEngine::write_chars(const char16_t* chars, u32 count) {
    if (!chars && count) return E_INVALIDARG;
    if (count == 0) return S_OK;
    return write_string(WStr(std::u16string_view(chars, count)));
}

u32 WriterEngine::write_comment(WStr text) {
    Impl& d = *m_impl;
    if (u32 hr = d.begin_markup()) return hr;
    std::u16string body;
    const std::u16string_view s = text.null ? std::u16string_view() : text.v;
    // "--" becomes "- -" pairwise and a final "-" gets a space (simple,
    // pi_comment_specials).
    std::u16string norm;
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] == u'-' && i + 1 < s.size() && s[i + 1] == u'-') {
            norm.append(u"- -");
            ++i;
        } else if (s[i] == u'-' && i + 1 == s.size()) {
            norm.append(u"- ");
        } else {
            norm.push_back(s[i]);
        }
    }
    d.emit(u"<!--");
    if (u32 hr = d.plain(norm, &body)) return d.emit_then(body, hr);
    d.emit(body);
    d.emit(u"-->");
    return S_OK;
}

u32 WriterEngine::write_doc_type(WStr name, WStr public_id, WStr system_id, WStr subset) {
    Impl& d = *m_impl;
    if (name.null) return E_INVALIDARG;  // doctype_pub_only op1
    if (!is_name(name.v)) return WC_E_NAMECHARACTER;
    if (!public_id.null)
        for (char16_t c : public_id.v)
            if (!is_pubid_char(c) || c == u'"') return WC_E_PUBLICID;  // doctype_bad
    const bool sys_dq = !system_id.null && system_id.v.find(u'"') != std::u16string_view::npos;
    const bool sys_sq = !system_id.null && system_id.v.find(u'\'') != std::u16string_view::npos;
    if (sys_dq && sys_sq) return WC_E_SYSTEMID;
    if (u32 hr = d.common()) return hr;
    d.lock_conformance();
    if (d.seen_doctype || !d.stack.empty() || d.doc == Doc::AfterRoot || d.fragment()) return d.invalid();
    d.effective = XmlConformanceLevel_Document;
    d.seen_doctype = true;
    d.before_markup();
    d.doc = Doc::Prolog;
    std::u16string out = u"<!DOCTYPE ";
    out.append(name.v);
    const char16_t q = sys_dq ? u'\'' : u'"';
    if (!public_id.null) {
        out.append(u" PUBLIC \"");
        out.append(public_id.v);
        out.append(u"\" ");
        out.push_back(q);
        if (!system_id.null) out.append(system_id.v);
        out.push_back(q);
    } else if (!system_id.null) {
        out.append(u" SYSTEM ");
        out.push_back(q);
        out.append(system_id.v);
        out.push_back(q);
    }
    if (!subset.null) {
        out.append(u" [");
        out.append(subset.v);
        out.append(u"]");
    }
    out.append(u">");
    d.emit(out);
    return S_OK;
}

u32 WriterEngine::write_element_string(WStr prefix, WStr local, WStr ns, WStr value) {
    if (u32 hr = m_impl->start_element(prefix, local, ns, false, {})) return hr;
    if (value.null) return m_impl->end_element(false, false, {});
    if (u32 hr = write_string(value)) return hr;
    if (value.v.empty()) m_impl->close_start_tag();
    return m_impl->end_element(true, false, {});
}

u32 WriterEngine::write_end_document() { return m_impl->end_document(); }
u32 WriterEngine::write_end_element() { return m_impl->end_element(false, false, {}); }
u32 WriterEngine::write_full_end_element() { return m_impl->end_element(true, false, {}); }

u32 WriterEngine::write_entity_ref(WStr name) {
    if (name.null) return E_INVALIDARG;
    if (!is_name(name.v)) return WC_E_NAMECHARACTER;
    if (u32 hr = m_impl->begin_content()) return hr;
    m_impl->emit(u"&");
    m_impl->emit(name.v);
    m_impl->emit(u";");
    return S_OK;
}

u32 WriterEngine::write_name(WStr name) {
    if (name.null) return E_INVALIDARG;
    if (!is_name(name.v)) return WC_E_NAMECHARACTER;
    if (u32 hr = m_impl->begin_content()) return hr;
    m_impl->emit(name.v);
    return S_OK;
}

u32 WriterEngine::write_nm_token(WStr token) {
    if (token.null) return E_INVALIDARG;
    if (!is_nmtoken(token.v)) return WC_E_NAMECHARACTER;
    if (u32 hr = m_impl->begin_content()) return hr;
    m_impl->emit(token.v);
    return S_OK;
}

u32 WriterEngine::write_node(ReaderView* reader, bool write_defaults) {
    if (!reader) return E_INVALIDARG;
    if (u32 hr = m_impl->common()) return hr;
    u32 type = 0;
    reader->node_type(&type);
    if (type == XmlNodeType_None) {
        const u32 hr = reader->read(&type);
        if (hr != S_OK) return hr == S_FALSE ? S_FALSE : hr;
    }
    if (type == XmlNodeType_Attribute) {
        reader->move_to_element();
        reader->node_type(&type);
    }
    u32 depth = 0;
    reader->depth(&depth);
    const bool element = type == XmlNodeType_Element && !reader->is_empty_element();
    if (u32 hr = m_impl->copy_node(reader, write_defaults, type)) return hr;
    u32 hr = reader->read(&type);
    if (element) {
        // Copy until this element's end tag (reported one level deeper).
        for (;;) {
            if (hr != S_OK) return hr == S_FALSE ? S_FALSE : hr;
            u32 d = 0;
            reader->depth(&d);
            const bool own_end = type == XmlNodeType_EndElement && d == depth + 1;
            if (u32 e = m_impl->copy_node(reader, write_defaults, type)) return e;
            hr = reader->read(&type);
            if (own_end) break;
        }
    }
    if (hr == S_OK) return S_OK;
    return hr == S_FALSE ? S_FALSE : hr;
}

u32 WriterEngine::write_node_shallow(ReaderView* reader, bool write_defaults) {
    if (!reader) return E_INVALIDARG;
    if (u32 hr = m_impl->common()) return hr;
    u32 type = 0;
    reader->node_type(&type);
    return m_impl->copy_node(reader, write_defaults, type);
}

u32 WriterEngine::write_processing_instruction(WStr name, WStr text) {
    Impl& d = *m_impl;
    if (name.null) return E_INVALIDARG;
    if (!is_name(name.v)) return WC_E_NAMECHARACTER;  // errors_sequence op12
    const std::u16string_view t = text.null ? std::u16string_view() : text.v;
    if (name.v == u"xml") return d.start_document(0, true, t);  // errors_sequence op11
    if (ascii_iequal(name.v, u"xml")) return WC_E_PI;  // pi_comment_specials op0
    if (u32 hr = d.begin_markup()) return hr;
    std::u16string norm;
    for (usize i = 0; i < t.size(); ++i) {
        if (t[i] == u'?' && i + 1 < t.size() && t[i + 1] == u'>') {
            norm.append(u"? ");  // "?>" -> "? >"
        } else {
            norm.push_back(t[i]);
        }
    }
    d.emit(u"<?");
    d.emit(name.v);
    std::u16string body;
    if (!norm.empty()) d.emit(u" ");
    if (u32 hr = d.plain(norm, &body)) return d.emit_then(body, hr);
    d.emit(body);
    d.emit(u"?>");
    return S_OK;
}

u32 WriterEngine::write_qualified_name(WStr local, WStr ns) {
    Impl& d = *m_impl;
    if (local.null) return E_INVALIDARG;
    if (!is_name(local.v, true)) return WC_E_NAMECHARACTER;
    if (u32 hr = d.begin_content()) return hr;
    if (ns.null || ns.v.empty()) {
        d.emit(local.v);
        return S_OK;
    }
    const NsEntry* b = d.binding_for_uri(ns.v, false);
    if (!b) return WR_E_NAMESPACEUNDECLARED;  // errors_ns op10
    if (!b->prefix->empty()) {
        d.emit(*b->prefix);
        d.emit(u":");
    }
    d.emit(local.v);
    return S_OK;
}

u32 WriterEngine::write_raw(WStr data) {
    if (data.null || data.v.empty()) return S_OK;
    return write_raw_chars(data.v.data(), static_cast<u32>(data.v.size()));
}

u32 WriterEngine::write_raw_chars(const char16_t* chars, u32 count) {
    Impl& d = *m_impl;
    if (!chars && count) return E_INVALIDARG;  // nulls op11
    if (count == 0) return S_OK;
    if (u32 hr = d.common()) return hr;
    d.lock_conformance();
    d.close_start_tag();
    if (!d.stack.empty()) d.stack.back().mixed = true;
    if (d.doc == Doc::Start) d.doc = Doc::Prolog;
    d.emit(std::u16string_view(chars, count));
    return S_OK;
}

u32 WriterEngine::write_start_document(u32 standalone) { return m_impl->start_document(standalone, false, {}); }

u32 WriterEngine::write_start_element(WStr prefix, WStr local, WStr ns) {
    return m_impl->start_element(prefix, local, ns, false, {});
}

u32 WriterEngine::write_string(WStr text) {
    Impl& d = *m_impl;
    if (text.null || text.v.empty()) return S_OK;
    if (u32 hr = d.begin_content()) return hr;
    std::u16string out;
    if (u32 hr = d.escape_text(text.v, &out)) return d.emit_then(out, hr);
    d.emit(out);
    return S_OK;
}

u32 WriterEngine::write_surrogate_char_entity(char16_t low, char16_t high) {
    Impl& d = *m_impl;
    if (high < 0xD800 || high > 0xDBFF || low < 0xDC00 || low > 0xDFFF) return WC_E_XMLCHARACTER;
    if (u32 hr = d.begin_content()) return hr;
    std::u16string out;
    d.char_ref(&out, 0x10000 + ((high - 0xD800u) << 10) + (low - 0xDC00u));
    d.emit(out);
    return S_OK;
}

u32 WriterEngine::write_whitespace(WStr text) {
    Impl& d = *m_impl;
    const std::u16string_view s = text.null ? std::u16string_view() : text.v;
    for (char16_t c : s)
        if (!is_xml_space(c)) return WR_E_NONWHITESPACE;  // errors_sequence op5
    if (s.empty()) return S_OK;
    if (u32 hr = d.common()) return hr;
    d.lock_conformance();
    d.close_start_tag();
    if (!d.stack.empty()) d.stack.back().mixed = true;
    if (d.doc == Doc::Start) d.doc = Doc::Prolog;
    std::u16string out;
    (void)d.plain(s, &out);
    d.emit(out);
    return S_OK;
}

u32 WriterEngine::flush() { return m_impl->flush(false); }

u32 WriterEngine::lite_write_attribute_string(std::u16string_view qname, WStr value) {
    Impl& d = *m_impl;
    if (u32 hr = d.common()) return hr;
    if (!d.start_tag_open) return d.invalid();
    return d.write_attr_text(qname, value.null ? std::u16string_view() : value.v);
}

u32 WriterEngine::lite_write_element_string(std::u16string_view qname, WStr value) {
    if (u32 hr = m_impl->start_element({}, {}, {}, true, qname)) return hr;
    if (value.null) return m_impl->end_element(false, true, qname);
    if (u32 hr = write_string(value)) return hr;
    if (value.v.empty()) m_impl->close_start_tag();
    return m_impl->end_element(true, true, qname);
}

u32 WriterEngine::lite_write_end_element(std::u16string_view qname) {
    return m_impl->end_element(false, true, qname);
}

u32 WriterEngine::lite_write_full_end_element(std::u16string_view qname) {
    return m_impl->end_element(true, true, qname);
}

u32 WriterEngine::lite_write_start_element(std::u16string_view qname) {
    return m_impl->start_element({}, {}, {}, true, qname);
}

void WriterEngine::finish() { m_impl->complete(true); }

} // namespace vitreo::winapi::xmllite
