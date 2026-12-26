// SPDX-License-Identifier: LGPL-2.1-only
/// @file xml_reader.cpp
/// @brief XmlLite IXmlReader engine. See xml_reader.hpp for the sources; the
/// comments below cite the recording (xmllite_probe{32,64}.expected) by case
/// name wherever behaviour comes from it rather than from Learn.

#include "winapi/system/xmllite/xml_reader.hpp"

#include "winapi/system/xmllite/xml_codec.hpp"
#include "winapi/system/xmllite/xmllite_constants.hpp"

#include <algorithm>
#include <array>

namespace vitreo::winapi::xmllite {

namespace {

constexpr char16_t kXmlNs[] = u"http://www.w3.org/XML/1998/namespace";
constexpr char16_t kXmlnsNs[] = u"http://www.w3.org/2000/xmlns/";

struct Pos {
    u32 line{0};
    u32 col{0};
};

/// One decoded text: the document, an external entity, or an internal
/// entity's replacement text (whose positions continue from where its
/// literal starts in the DTD: dtd_entity_nested, ent_charref_in_value).
struct CharSource {
    // Byte side (decoded sources only).
    ByteSource source;
    std::vector<u8> raw;
    usize raw_pos{0};
    bool raw_eof{false};
    u32 stream_error{0};
    enum class Mode { Utf8, Utf16Le, Utf16Be, Ucs4Le, Ucs4Be, Single } mode{Mode::Utf8};
    u32 codepage{kCpUtf8};
    bool decoded{false};
    /// Once the declaration has been dealt with, every buffer read from
    /// the stream is decoded at once, so a malformed byte anywhere in it
    /// fails the next Read before any node from that buffer is returned
    /// (enc_bad_utf8, enc_truncated_utf8, CP read 1200).
    bool eager{false};

    std::u16string chars;
    std::vector<u32> raw_off;  ///< raw offset where each unit's character starts
    /// Set when decoding stopped: the HRESULT and the index it belongs to.
    u32 decode_error{0};
    bool done{false};

    Pos base{1, 1};
    std::vector<usize> line_starts{0};
    usize scanned{0};

    bool fill(usize need) {
        while (raw.size() - raw_pos < need && !raw_eof) {
            if (!source) {
                raw_eof = true;
                break;
            }
            u8 buf[4096];
            u32 got = 0;
            const u32 hr = source(buf, sizeof buf, &got);
            if (got > sizeof buf) got = sizeof buf;
            raw.insert(raw.end(), buf, buf + got);
            if (static_cast<i32>(hr) < 0) {
                stream_error = hr;
                raw_eof = true;
            } else if (hr == 1 /*S_FALSE*/ || got == 0) {
                raw_eof = true;
            }
        }
        return raw.size() - raw_pos >= need;
    }

    void push(u32 cp, u32 off) {
        if (cp >= 0x10000) {
            cp -= 0x10000;
            chars.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            chars.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            raw_off.push_back(off);
            raw_off.push_back(off);
        } else {
            chars.push_back(static_cast<char16_t>(cp));
            raw_off.push_back(off);
        }
    }

    /// Decode one character. False at the end or on a decode error.
    bool decode_one() {
        if (done) return false;
        if (!decoded) {
            done = true;
            return false;
        }
        const u32 off = static_cast<u32>(raw_pos);
        auto stop = [&](u32 hr) {
            decode_error = hr;
            done = true;
            return false;
        };
        auto end_or_truncated = [&]() {
            if (raw.size() == raw_pos) {
                done = true;
                if (stream_error) decode_error = stream_error;
                return false;
            }
            // A trailing incomplete sequence (enc_truncated_utf8, enc_utf16_odd).
            return stop(MX_E_ENCODINGSIGNATURE);
        };
        switch (mode) {
            case Mode::Utf8: {
                if (!fill(1)) return end_or_truncated();
                const u8 b0 = raw[raw_pos];
                if (b0 < 0x80) {
                    ++raw_pos;
                    push(b0, off);
                    return true;
                }
                u32 len = 0, cp = 0;
                if (b0 >= 0xC2 && b0 <= 0xDF) { len = 2; cp = b0 & 0x1F; }
                else if (b0 >= 0xE0 && b0 <= 0xEF) { len = 3; cp = b0 & 0x0F; }
                else if (b0 >= 0xF0 && b0 <= 0xF4) { len = 4; cp = b0 & 0x07; }
                else return stop(WC_E_XMLCHARACTER);
                if (!fill(len)) {
                    // Valid so far but cut off by the end of input?
                    for (usize i = raw_pos + 1; i < raw.size(); ++i)
                        if ((raw[i] & 0xC0) != 0x80) return stop(WC_E_XMLCHARACTER);
                    return end_or_truncated();
                }
                for (u32 i = 1; i < len; ++i) {
                    const u8 b = raw[raw_pos + i];
                    if ((b & 0xC0) != 0x80) return stop(WC_E_XMLCHARACTER);
                    cp = (cp << 6) | (b & 0x3F);
                }
                if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                    (cp >= 0xD800 && cp <= 0xDFFF))
                    return stop(WC_E_XMLCHARACTER);
                raw_pos += len;
                push(cp, off);
                return true;
            }
            case Mode::Utf16Le:
            case Mode::Utf16Be: {
                if (!fill(2)) return end_or_truncated();
                const bool le = mode == Mode::Utf16Le;
                const u16 u = le ? static_cast<u16>(raw[raw_pos] | (raw[raw_pos + 1] << 8))
                                 : static_cast<u16>((raw[raw_pos] << 8) | raw[raw_pos + 1]);
                raw_pos += 2;
                chars.push_back(static_cast<char16_t>(u));
                raw_off.push_back(off);
                return true;
            }
            case Mode::Ucs4Le:
            case Mode::Ucs4Be: {
                if (!fill(4)) return end_or_truncated();
                const u8* p = raw.data() + raw_pos;
                const u32 b0 = p[0], b1 = p[1], b2 = p[2], b3 = p[3];
                const u32 cp = mode == Mode::Ucs4Le ? (b0 | (b1 << 8) | (b2 << 16) | (b3 << 24))
                                                    : ((b0 << 24) | (b1 << 16) | (b2 << 8) | b3);
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return stop(WC_E_XMLCHARACTER);
                raw_pos += 4;
                push(cp, off);
                return true;
            }
            case Mode::Single: {
                if (!fill(1)) return end_or_truncated();
                const auto ch = decode_single_byte(codepage, raw[raw_pos]);
                if (!ch) return stop(WC_E_XMLCHARACTER);
                ++raw_pos;
                push(*ch, off);
                return true;
            }
        }
        return false;
    }

    /// Whether unit @p i exists (decoding as needed).
    bool has(usize i) {
        while (chars.size() <= i) {
            if (!decode_one()) return false;
            if (eager)
                while (!done && raw_pos < raw.size()) decode_one();
        }
        return true;
    }

    void make_eager() {
        if (eager || !decoded) return;
        eager = true;
        while (!done && raw_pos < raw.size()) decode_one();
    }

    /// Throw away decoded units from @p i on and decode them again with a
    /// new mode (encoding switch after the declaration).
    void redecode_from(usize i, Mode m, u32 cp) {
        if (i < chars.size()) {
            raw_pos = raw_off[i];
            chars.resize(i);
            raw_off.resize(i);
        }
        mode = m;
        codepage = cp;
        decode_error = 0;
        done = false;
        if (scanned > i) scanned = i;
        while (line_starts.size() > 1 && line_starts.back() > i) line_starts.pop_back();
    }

    Pos pos_of(usize i) {
        // Extend the line table up to i. "\r\n" is one break; a lone "\r"
        // or "\n" is one (crlf: the end tag after "l1\r\nl2\rl3\n" is line 5).
        while (scanned < i && scanned < chars.size()) {
            const char16_t c = chars[scanned];
            if (c == u'\n') {
                line_starts.push_back(scanned + 1);
            } else if (c == u'\r') {
                const bool crlf = has(scanned + 1) && chars[scanned + 1] == u'\n';
                if (!crlf) line_starts.push_back(scanned + 1);
            }
            ++scanned;
        }
        auto it = std::upper_bound(line_starts.begin(), line_starts.end(), i);
        const usize line_index = static_cast<usize>(it - line_starts.begin()) - 1;
        const usize start = line_starts[line_index];
        Pos p;
        p.line = base.line + static_cast<u32>(line_index);
        p.col = static_cast<u32>(i - start) + (line_index == 0 ? base.col : 1);
        return p;
    }
};

struct Attr {
    std::u16string prefix, local, qname, ns, value;
    Pos pos;
    bool is_default{false};
    bool is_xmlns{false};
};

struct Node {
    u32 type{XmlNodeType_None};
    u32 depth{0};
    Pos pos;
    std::u16string prefix, local, qname, ns, value;
    bool empty{false};
    std::vector<Attr> attrs;
    usize chunk_offset{0};
    bool value_returned{false};
    u32 deferred_error{0};
    Pos deferred_pos;
};

struct Frame {
    std::shared_ptr<CharSource> src;
    usize pos{0};
    std::u16string entity;  ///< empty for the document itself
};

struct EntityDecl {
    std::u16string name;
    bool parameter{false};
    bool external{false};
    bool unparsed{false};
    std::u16string value;  ///< internal replacement text
    Pos value_pos;          ///< where the literal's text starts
    std::u16string public_id, system_id;
};

struct AttDefault {
    std::u16string qname;
    std::u16string value;
    Pos pos;
    bool tokenized{false};
};

struct AttDecl {
    std::u16string qname;
    bool tokenized{false};
};

struct OpenElement {
    std::u16string qname, prefix, local, ns;
    usize ns_mark{0};
};

enum class DocState { Start, Prolog, Content, Epilog, Eof, Error };

} // namespace

struct ReaderEngine::Impl {
    ReaderEngine* owner{nullptr};

    // Properties (defaults measured: API getprop lines).
    i64 conformance{XmlConformanceLevel_Document};
    i64 random_access{0};
    i64 dtd_processing{DtdProcessing_Prohibit};
    i64 max_depth{256};
    i64 max_entity_expansion{100000};

    bool has_input{false};
    bool closed{true};  ///< no SetInput yet: ReadState Closed
    ReaderInput input;
    std::vector<Frame> frames;
    DocState state{DocState::Start};
    bool seen_root{false};
    bool seen_doctype{false};
    bool pending_pop{false};
    bool started{false};
    bool lock_decl_encoding{false};

    std::vector<OpenElement> stack;
    std::vector<std::pair<std::u16string, std::u16string>> ns_scope;  // (prefix, uri)
    std::vector<EntityDecl> entities;
    std::vector<std::pair<std::u16string, std::vector<AttDefault>>> att_defaults;
    std::vector<std::pair<std::u16string, std::vector<AttDecl>>> att_decls;

    Node node;
    u32 err{0};
    Pos err_pos;

    // ---------------------------------------------------------------- utils
    Frame& cur() { return frames.back(); }

    i32 peek(usize k = 0) {
        Frame& f = cur();
        if (f.src->eager && f.src->decode_error) {
            fail(f.src->decode_error, f.src->pos_of(f.src->chars.size()));
            return -1;
        }
        if (!f.src->has(f.pos + k)) {
            if (f.src->decode_error && f.pos + k == f.src->chars.size())
                fail(f.src->decode_error, f.src->pos_of(f.src->chars.size()));
            return -1;
        }
        return f.src->chars[f.pos + k];
    }
    void advance(usize n = 1) { cur().pos += n; }
    Pos here() { return cur().src->pos_of(cur().pos); }
    Pos at(usize k) { return cur().src->pos_of(cur().pos + k); }

    bool fail(u32 hr, Pos p) {
        if (!err) {
            err = hr;
            err_pos = p;
        }
        return false;
    }
    /// The end of the current frame was reached where more was required.
    bool fail_eof() {
        if (err) return false;
        CharSource& s = *cur().src;
        if (s.decode_error) return fail(s.decode_error, s.pos_of(s.chars.size()));
        return fail(MX_E_INPUTEND, s.pos_of(s.chars.size()));
    }

    bool match(std::u16string_view lit) {
        for (usize i = 0; i < lit.size(); ++i)
            if (peek(i) != lit[i]) return false;
        return true;
    }

    bool skip_ws() {
        bool any = false;
        for (;;) {
            const i32 c = peek();
            if (c < 0 || !is_xml_space(static_cast<u32>(c))) return any;
            advance();
            any = true;
        }
    }

    /// The code point at offset k (surrogate pairs joined); 0 at the end.
    u32 cp_at(usize k, usize* units) {
        const i32 c = peek(k);
        *units = 1;
        if (c < 0) return 0;
        if (c >= 0xD800 && c <= 0xDBFF) {
            const i32 d = peek(k + 1);
            if (d >= 0xDC00 && d <= 0xDFFF) {
                *units = 2;
                return 0x10000 + ((static_cast<u32>(c) - 0xD800) << 10) + (static_cast<u32>(d) - 0xDC00);
            }
            return 0xFFFFFFFF;  // lone surrogate: not a character
        }
        if (c >= 0xDC00 && c <= 0xDFFF) return 0xFFFFFFFF;
        return static_cast<u32>(c);
    }

    /// A Name. @p qname: also split into prefix/local with the NC_E rules
    /// (err_badname, err_qname, colon_start, colon_end, end_tag_noclose).
    bool parse_name(std::u16string* out, bool qname, std::u16string* prefix = nullptr,
                    std::u16string* local = nullptr) {
        const Pos start = here();
        usize n = 0;
        u32 c = cp_at(0, &n);
        if (peek() < 0) return err ? false : fail_eof();  // err_lt_eof
        if (!is_name_start(c) || (qname && c == ':'))
            return fail(qname ? NC_E_QNAMECHARACTER : WC_E_NAMECHARACTER, start);
        out->clear();
        i64 colon = -1;
        for (;;) {
            c = cp_at(0, &n);
            if (peek() < 0) {
                if (err) return false;
                // The name ran into the end of input.
                return fail(qname ? NC_E_QNAMECHARACTER : WC_E_NAMECHARACTER, start);
            }
            if (!is_name_char(c)) break;
            if (qname && c == ':') {
                if (colon >= 0) return fail(NC_E_QNAMECOLON, here());
                colon = static_cast<i64>(out->size());
                out->push_back(u':');
                advance();
                // A colon must be followed by an NCName start.
                usize m = 0;
                const u32 d = cp_at(0, &m);
                if (peek() < 0) {
                    if (err) return false;
                    return fail(NC_E_QNAMECHARACTER, start);
                }
                if (!is_name_start(d) || d == ':') return fail(WC_E_NAME, here());
                continue;
            }
            for (usize i = 0; i < n; ++i) out->push_back(static_cast<char16_t>(peek(i)));
            advance(n);
        }
        if (prefix && local) {
            if (colon >= 0) {
                *prefix = out->substr(0, static_cast<usize>(colon));
                *local = out->substr(static_cast<usize>(colon) + 1);
            } else {
                prefix->clear();
                *local = *out;
            }
        }
        return true;
    }

    // ------------------------------------------------------------ encodings
    static CharSource::Mode mode_for(u32 cp) {
        switch (cp) {
            case kCpUtf8: return CharSource::Mode::Utf8;
            case kCpUtf16: return CharSource::Mode::Utf16Le;
            case kCpUtf16Be: return CharSource::Mode::Utf16Be;
            case kCpUcs4: return CharSource::Mode::Ucs4Le;
            case kCpUcs4Be: return CharSource::Mode::Ucs4Be;
            default: return CharSource::Mode::Single;
        }
    }
    static bool multi_byte_mode(CharSource::Mode m) {
        return m == CharSource::Mode::Utf16Le || m == CharSource::Mode::Utf16Be || m == CharSource::Mode::Ucs4Le ||
               m == CharSource::Mode::Ucs4Be;
    }

    /// Pick the decoder from the first bytes (XML 1.0 Appendix F) or the
    /// forced code page, and skip a byte order mark.
    std::shared_ptr<CharSource> open_source(const ReaderInput& in, bool* forced_fixed) {
        auto s = std::make_shared<CharSource>();
        s->source = in.source;
        s->decoded = true;
        *forced_fixed = false;
        s->fill(4);
        const auto& r = s->raw;
        auto starts = [&](std::initializer_list<u8> sig) {
            if (r.size() < sig.size()) return false;
            usize i = 0;
            for (u8 b : sig)
                if (r[i++] != b) return false;
            return true;
        };
        if (in.codepage != 0) {
            s->mode = mode_for(in.codepage);
            s->codepage = in.codepage;
            *forced_fixed = !in.hint;
            if (s->mode == CharSource::Mode::Utf8 && starts({0xEF, 0xBB, 0xBF})) s->raw_pos = 3;
            if (s->mode == CharSource::Mode::Utf16Le && starts({0xFF, 0xFE})) s->raw_pos = 2;
            return s;
        }
        if (starts({0x00, 0x00, 0xFE, 0xFF})) { s->mode = CharSource::Mode::Ucs4Be; s->codepage = kCpUcs4Be; s->raw_pos = 4; }
        else if (starts({0xFF, 0xFE, 0x00, 0x00})) { s->mode = CharSource::Mode::Ucs4Le; s->codepage = kCpUcs4; s->raw_pos = 4; }
        else if (starts({0xEF, 0xBB, 0xBF})) { s->mode = CharSource::Mode::Utf8; s->codepage = kCpUtf8; s->raw_pos = 3; }
        else if (starts({0xFF, 0xFE})) { s->mode = CharSource::Mode::Utf16Le; s->codepage = kCpUtf16; s->raw_pos = 2; }
        else if (starts({0xFE, 0xFF})) { s->mode = CharSource::Mode::Utf16Be; s->codepage = kCpUtf16Be; s->raw_pos = 2; }
        else if (starts({0x3C, 0x00, 0x00, 0x00})) { s->mode = CharSource::Mode::Ucs4Le; s->codepage = kCpUcs4; }
        else if (starts({0x00, 0x00, 0x00, 0x3C})) { s->mode = CharSource::Mode::Ucs4Be; s->codepage = kCpUcs4Be; }
        else if (starts({0x3C, 0x00})) { s->mode = CharSource::Mode::Utf16Le; s->codepage = kCpUtf16; }
        else if (starts({0x00, 0x3C})) { s->mode = CharSource::Mode::Utf16Be; s->codepage = kCpUtf16Be; }
        else { s->mode = CharSource::Mode::Utf8; s->codepage = kCpUtf8; }
        return s;
    }

    static std::shared_ptr<CharSource> text_source(std::u16string text, Pos base) {
        auto s = std::make_shared<CharSource>();
        s->chars = std::move(text);
        s->raw_off.assign(s->chars.size(), 0);
        s->done = true;
        s->base = base;
        return s;
    }

    // -------------------------------------------------------------- reset
    void reset_parse() {
        frames.clear();
        state = DocState::Start;
        seen_root = seen_doctype = pending_pop = started = false;
        stack.clear();
        ns_scope.clear();
        entities.clear();
        att_defaults.clear();
        att_decls.clear();
        node = Node{};
        err = 0;
        err_pos = {};
    }

    // ------------------------------------------------------------ the Read
    bool fragment_rules() const {
        if (conformance == XmlConformanceLevel_Fragment) return true;
        // Auto behaves as a fragment until a DOCTYPE makes it a document
        // (auto_text, auto_two, auto_decl_text).
        return conformance == XmlConformanceLevel_Auto && !seen_doctype;
    }

    u32 read(u32* type) {
        if (!has_input) {
            if (type) *type = XmlNodeType_None;  // read-after-bad: S_FALSE, t=0
            return 1;
        }
        if (state == DocState::Error) {
            if (type) *type = XmlNodeType_None;
            return err;
        }
        if (node.deferred_error) {
            // A lazily scanned value was malformed (lazy_text_err, cdata_bad).
            fail(node.deferred_error, node.deferred_pos);
            return enter_error(type);
        }
        if (state == DocState::Eof) {
            if (type) *type = XmlNodeType_None;
            return 1;
        }
        if (!started) {
            started = true;
            bool fixed = false;
            auto src = open_source(input, &fixed);
            lock_decl_encoding = fixed;
            frames.push_back(Frame{src, 0, {}});
            if (!match(u"<?xml")) src->make_eager();
            if (input.bad_encoding) {
                fail(MX_E_ENCODINGSIGNATURE, Pos{0, 1});  // input_name_bad
                return enter_error(type);
            }
        }
        if (pending_pop) {
            pending_pop = false;
            ns_scope.resize(stack.back().ns_mark);
            stack.pop_back();
            if (stack.empty() && state == DocState::Content) state = DocState::Epilog;
        }
        node = Node{};
        ++owner->m_serial;
        owner->m_attr = -1;
        if (!next_node()) return enter_error(type);
        if (state == DocState::Eof) {
            node = Node{};
            if (type) *type = XmlNodeType_None;
            return 1;
        }
        if (type) *type = node.type;
        return 0;
    }

    u32 enter_error(u32* type) {
        state = DocState::Error;
        node = Node{};
        owner->m_attr = -1;
        if (type) *type = XmlNodeType_None;
        return err;
    }

    bool at_top() const { return stack.empty(); }

    bool next_node() {
        for (;;) {
            const i32 c = peek();
            if (c < 0) {
                if (err) return false;
                if (frames.size() > 1) {
                    frames.pop_back();
                    continue;
                }
                if (!stack.empty()) return fail_eof();
                if (!fragment_rules() && !seen_root) {
                    CharSource& s = *cur().src;
                    return fail(WC_E_ROOTELEMENT, s.pos_of(s.chars.size()));
                }
                state = DocState::Eof;
                return true;
            }
            if (c == '<') {
                const i32 c1 = peek(1);
                if (c1 == '?') return parse_pi();
                if (c1 == '!') {
                    if (match(u"<!--")) return parse_comment();
                    if (peek(2) == '[') {
                        if (at_top()) return fail(WC_E_ROOTELEMENT, at(2));  // cdata_top
                        return parse_cdata();
                    }
                    if (match(u"<!DOCTYPE")) {
                        if (state != DocState::Start && state != DocState::Prolog) return fail(WC_E_SYNTAX, at(2));
                        if (seen_doctype || seen_root || frames.size() > 1) return fail(WC_E_SYNTAX, at(2));
                        if (dtd_processing != DtdProcessing_Parse) return fail(WC_E_DTDPROHIBITED, at(2));
                        return parse_doctype();
                    }
                    if (peek(2) < 0 && err) return false;
                    return fail(WC_E_SYNTAX, at(2));  // bang_other
                }
                if (c1 == '/' && !stack.empty()) return parse_end_tag();
                return parse_element();
            }
            return parse_text();
        }
    }

    // --------------------------------------------------------- processing
    bool parse_pi() {
        const bool at_start = state == DocState::Start && frames.size() == 1 && cur().pos == 0;
        advance(2);
        const Pos target_pos = here();
        std::u16string target;
        if (!parse_name(&target, false)) return false;
        if (target.find(u':') != std::u16string::npos) {
            return fail(NC_E_NAMECOLON, cur().src->pos_of(cur().pos - target.size() + target.find(u':')));
        }
        if (ascii_iequal(target, u"xml")) {
            if (target == u"xml" && at_start && is_xml_space(static_cast<u32>(std::max(peek(), 0))))
                return parse_xml_decl(target_pos);
            return fail(WC_E_TEXTXMLDECL, target_pos);  // err_decl_late, err_pi_xml, pi_xml_upper
        }
        std::u16string data;
        if (!match(u"?>")) {
            if (!skip_ws()) {
                if (peek() < 0) return err ? false : fail_eof();
                return fail(WC_E_WHITESPACE, here());
            }
            for (;;) {
                if (match(u"?>")) break;
                const i32 c = peek();
                if (c < 0) return err ? false : fail_eof();
                if (!append_char(&data, true)) return false;
            }
        }
        advance(2);
        note_top_level();
        node.type = XmlNodeType_ProcessingInstruction;
        node.pos = target_pos;
        node.local = node.qname = target;
        node.value = std::move(data);
        node.depth = static_cast<u32>(stack.size());
        return true;
    }

    /// Append the character at the cursor (validated, newlines
    /// normalized to \n) and advance.
    bool append_char(std::u16string* out, bool normalize) {
        usize n = 0;
        const Pos p = here();
        const u32 c = cp_at(0, &n);
        if (!is_xml_char(c)) return fail(WC_E_XMLCHARACTER, p);
        if (normalize && c == '\r') {
            advance();
            if (peek() == '\n') advance();
            out->push_back(u'\n');
            return true;
        }
        for (usize i = 0; i < n; ++i) out->push_back(static_cast<char16_t>(peek(i)));
        advance(n);
        return true;
    }

    void note_top_level() {
        if (state == DocState::Start) state = DocState::Prolog;
    }

    bool parse_decl_value(std::u16string* out, Pos* value_pos) {
        skip_ws();
        if (peek() != '=') {
            if (peek() < 0) return err ? false : fail_eof();
            return fail(WC_E_EQUAL, here());
        }
        advance();
        skip_ws();
        const i32 q = peek();
        if (q != '"' && q != '\'') {
            if (q < 0) return err ? false : fail_eof();
            return fail(WC_E_QUOTE, here());  // decl_noquote
        }
        advance();
        *value_pos = here();
        out->clear();
        for (;;) {
            const i32 c = peek();
            if (c < 0) return err ? false : fail_eof();
            if (c == q) break;
            out->push_back(static_cast<char16_t>(c));
            advance();
        }
        advance();
        return true;
    }

    bool parse_xml_decl(Pos node_pos) {
        node.type = XmlNodeType_XmlDeclaration;
        node.pos = node_pos;
        node.local = node.qname = u"xml";
        node.depth = 0;
        // version (required), encoding, standalone, in that order.
        static constexpr const char16_t* kNames[] = {u"version", u"encoding", u"standalone"};
        usize next = 0;
        std::u16string encoding_name;
        bool have_encoding = false;
        for (;;) {
            const bool ws = skip_ws();
            if (match(u"?>")) break;
            if (peek() < 0) return err ? false : fail_eof();
            const Pos name_pos = here();
            if (!ws) return fail(WC_E_XMLDECL, name_pos);
            usize which = 3;
            for (usize i = next; i < 3; ++i) {
                if (match(kNames[i]) && !is_name_char(static_cast<u32>(std::max(peek(std::u16string_view(kNames[i]).size()), 0)))) {
                    which = i;
                    break;
                }
            }
            if (which == 3 || (next == 0 && which != 0)) return fail(WC_E_XMLDECL, name_pos);
            advance(std::u16string_view(kNames[which]).size());
            std::u16string value;
            Pos value_pos;
            if (!parse_decl_value(&value, &value_pos)) return false;
            if (which == 0) {
                bool ok = value.size() >= 3 && value[0] == u'1' && value[1] == u'.';
                for (usize i = 2; ok && i < value.size(); ++i) ok = value[i] >= u'0' && value[i] <= u'9';
                if (!ok || value != u"1.0") return fail(WC_E_XMLDECL, value_pos);  // decl_bad_version
            } else if (which == 1) {
                bool ok = !value.empty() && ((value[0] >= 'A' && value[0] <= 'Z') || (value[0] >= 'a' && value[0] <= 'z'));
                for (usize i = 1; ok && i < value.size(); ++i) {
                    const char16_t ch = value[i];
                    ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                         ch == '.' || ch == '_' || ch == '-';
                }
                if (!ok) return fail(WC_E_ENCNAME, value_pos);  // enc_badname
                encoding_name = value;
                have_encoding = true;
            } else {
                if (value != u"yes" && value != u"no") return fail(WC_E_XMLDECL, value_pos);
            }
            Attr a;
            a.local = a.qname = kNames[which];
            a.value = value;
            a.pos = name_pos;
            node.attrs.push_back(std::move(a));
            next = which + 1;
        }
        advance(2);
        state = DocState::Prolog;
        struct Eager {
            CharSource* s;
            ~Eager() { s->make_eager(); }
        } eager_after{cur().src.get()};
        if (have_encoding && !lock_decl_encoding) {
            CharSource& s = *cur().src;
            const auto cp = reader_codepage_for_name(encoding_name);
            if (!cp) return fail(MX_E_ENCODINGSIGNATURE, here());  // enc_unknown
            const auto target = mode_for(*cp);
            const bool from_multi = multi_byte_mode(s.mode);
            const bool to_multi = multi_byte_mode(target);
            if (from_multi != to_multi) return fail(MX_E_ENCODINGSWITCH, here());  // enc_utf16_label_utf8
            if (!from_multi && s.codepage != *cp) s.redecode_from(cur().pos, target, *cp);
        }
        return true;
    }

    bool parse_comment() {
        advance(4);
        const Pos content = here();
        std::u16string text;
        for (;;) {
            const i32 c = peek();
            if (c < 0) {
                if (err) return false;
                return fail(WC_E_COMMENT, content);  // comment_unclosed
            }
            if (c == '-' && peek(1) == '-') {
                if (peek(2) == '>') break;
                return fail(WC_E_COMMENT, here());  // err_comment_dash, comment_end_dash
            }
            if (!append_char(&text, true)) return false;
        }
        advance(3);
        note_top_level();
        node.type = XmlNodeType_Comment;
        node.pos = content;
        node.value = std::move(text);
        node.depth = static_cast<u32>(stack.size());
        return true;
    }

    bool parse_cdata() {
        if (!match(u"<![CDATA[")) {
            if (err) return false;
            return fail(WC_E_CDSECT, at(3));  // cdata_typo
        }
        advance(9);
        const Pos content = here();
        node.type = XmlNodeType_CDATA;
        node.pos = content;
        node.depth = static_cast<u32>(stack.size());
        std::u16string text;
        bool first = true;
        for (;;) {
            if (match(u"]]>")) break;
            const i32 c = peek();
            if (c < 0) {
                if (err) return false;
                const Pos p = here();
                if (first) return fail(WC_E_CDSECT, p);
                defer(WC_E_CDSECT, p);  // cdata_bad: the node is returned first
                return true;
            }
            if (!append_char(&text, true)) {
                if (first) return false;
                defer(err, err_pos);
                err = 0;
                return true;
            }
            first = false;
        }
        advance(3);
        node.value = std::move(text);
        return true;
    }

    void defer(u32 hr, Pos p) {
        node.deferred_error = hr;
        node.deferred_pos = p;
    }

    // ------------------------------------------------------------- text
    const EntityDecl* find_entity(std::u16string_view name, bool parameter) const {
        for (const auto& e : entities)
            if (e.parameter == parameter && e.name == name) return &e;
        return nullptr;
    }

    bool entity_active(std::u16string_view name) const {
        for (const Frame& f : frames)
            if (f.entity == name) return true;
        return false;
    }

    /// A character reference at the cursor ("&#"), appended as UTF-16.
    bool parse_char_ref(std::u16string* out) {
        advance(2);
        bool hex = false;
        if (peek() == 'x') {
            hex = true;
            advance();
        }
        const Pos digits = here();
        u64 value = 0;
        for (;;) {
            const i32 c = peek();
            if (c < 0) break;
            u32 d = 0;
            if (c >= '0' && c <= '9') d = static_cast<u32>(c - '0');
            else if (hex && c >= 'a' && c <= 'f') d = static_cast<u32>(c - 'a' + 10);
            else if (hex && c >= 'A' && c <= 'F') d = static_cast<u32>(c - 'A' + 10);
            else break;
            value = value * (hex ? 16 : 10) + d;
            if (value > 0x10FFFF) value = 0x110000;
            advance();
        }
        if (peek() != ';') {
            if (peek() < 0) return err ? false : fail_eof();
            return fail(WC_E_SEMICOLON, here());  // err_charref_hex, err_charref_dec, charref_nosemi
        }
        if (!is_xml_char(static_cast<u32>(value))) return fail(WC_E_XMLCHARACTER, digits);
        advance();
        if (value >= 0x10000) {
            const u32 v = static_cast<u32>(value) - 0x10000;
            out->push_back(static_cast<char16_t>(0xD800 + (v >> 10)));
            out->push_back(static_cast<char16_t>(0xDC00 + (v & 0x3FF)));
        } else {
            out->push_back(static_cast<char16_t>(value));
        }
        return true;
    }

    enum class RefResult { Char, Pushed, Empty, Failed };

    /// A general entity reference at the cursor ("&name;"). Predefined
    /// entities append their character; others push a frame.
    RefResult parse_entity_ref(std::u16string* out, bool in_attribute) {
        advance();
        const Pos name_pos = here();
        std::u16string name;
        if (!parse_name(&name, false)) {
            // "& b" and "&;" (err_amp_alone, entref_noname).
            err = 0;
            fail(WC_E_NAMECHARACTER, name_pos);
            return RefResult::Failed;
        }
        if (peek() != ';') {
            if (peek() < 0) {
                if (!err) fail_eof();
                return RefResult::Failed;
            }
            fail(WC_E_SEMICOLON, here());  // entref_nosemi, attr_amp_bad
            return RefResult::Failed;
        }
        advance();
        const EntityDecl* e = find_entity(name, false);
        if (!e) {
            static constexpr std::pair<const char16_t*, char16_t> kPredef[] = {
                {u"lt", u'<'}, {u"gt", u'>'}, {u"amp", u'&'}, {u"apos", u'\''}, {u"quot", u'"'}};
            for (const auto& [n, ch] : kPredef) {
                if (name == n) {
                    out->push_back(ch);
                    return RefResult::Char;
                }
            }
            fail(WC_E_UNDECLAREDENTITY, name_pos);
            return RefResult::Failed;
        }
        if (entity_active(name)) {
            fail(WC_E_NORECURSION, name_pos);  // dtd_entity_recursive
            return RefResult::Failed;
        }
        if (e->unparsed) {
            fail(WC_E_PARSEDENTITY, name_pos);  // ndata
            return RefResult::Failed;
        }
        if (e->external) {
            if (in_attribute) {
                fail(WC_E_NOEXTERNALENTITYREF, name_pos);  // ext_in_attr
                return RefResult::Failed;
            }
            if (!owner->m_resolver) return RefResult::Empty;  // ext_noresolver
            std::optional<ReaderInput> resolved;
            const u32 hr = owner->m_resolver(input.base_uri, e->public_id, e->system_id, &resolved);
            if (static_cast<i32>(hr) < 0) {
                fail(hr, here());  // ext_fail: after the reference
                return RefResult::Failed;
            }
            if (!resolved) return RefResult::Empty;  // ext_null
            bool fixed = false;
            auto src = open_source(*resolved, &fixed);
            frames.push_back(Frame{src, 0, name});
            skip_text_decl();
            src->make_eager();
            if (err) return RefResult::Failed;
            return RefResult::Pushed;
        }
        frames.push_back(Frame{text_source(e->value, e->value_pos), 0, name});
        return RefResult::Pushed;
    }

    /// An external parsed entity may start with a text declaration
    /// (ext_textdecl); it is consumed, not reported.
    void skip_text_decl() {
        if (!match(u"<?xml") || !is_xml_space(static_cast<u32>(std::max(peek(5), 0)))) return;
        while (!match(u"?>")) {
            if (peek() < 0) {
                if (!err) fail_eof();
                return;
            }
            advance();
        }
        advance(2);
    }

    bool parse_text() {
        const usize base_frames = frames.size();
        const Pos start = here();
        const bool top = at_top();
        std::u16string text;
        bool ws_only = true;
        // Read scans the leading whitespace and the first character (or
        // the references that produce it) itself; an error after that is
        // reported by GetValue or the next Read (err_amp_alone,
        // lazy_text_err; an error inside the first reference's expansion
        // is immediate: dtd_entity_recursive).
        bool eager = true;
        auto finish = [&](bool deferred_error) {
            note_top_level();
            node.type = ws_only && !deferred_error ? XmlNodeType_Whitespace : XmlNodeType_Text;
            node.pos = start;
            node.value = std::move(text);
            node.depth = static_cast<u32>(stack.size());
            return true;
        };
        auto error_here = [&]() {
            if (eager) return false;
            defer(err, err_pos);
            err = 0;
            return finish(true);
        };
        for (;;) {
            i32 c = peek();
            if (c < 0) {
                if (err) return error_here();
                if (frames.size() > base_frames) {
                    frames.pop_back();
                    continue;
                }
                break;
            }
            if (c == '<') break;
            if (top && !fragment_rules() && !is_xml_space(static_cast<u32>(c)))
                return fail(WC_E_SYNTAX, here());  // err_text_root, ws_before_text_top
            if (c == '&') {
                if (peek(1) == '#') {
                    if (!parse_char_ref(&text)) return error_here();
                    ws_only = false;
                    eager = false;
                } else {
                    const usize before = text.size();
                    const RefResult r = parse_entity_ref(&text, false);
                    if (r == RefResult::Failed) return error_here();
                    if (text.size() != before) {
                        ws_only = false;
                        eager = false;
                    }
                }
                continue;
            }
            if (c == ']' && peek(1) == ']' && peek(2) == '>') {
                fail(WC_E_CDSECTEND, here());  // err_cdend
                return error_here();
            }
            const bool space = is_xml_space(static_cast<u32>(c));
            if (!append_char(&text, true)) return error_here();
            if (!space) {
                ws_only = false;
                eager = false;
            }
        }
        // A reference whose expansion starts with markup gives no text
        // node of its own (ext_resolver, ent_charref_in_value).
        if (text.empty()) return next_node();
        return finish(false);
    }

    // ---------------------------------------------------------- elements
    const std::u16string* lookup_ns(std::u16string_view prefix) const {
        if (prefix == u"xml") {
            static const std::u16string xml(kXmlNs);
            return &xml;
        }
        if (prefix == u"xmlns") {
            static const std::u16string xmlns(kXmlnsNs);
            return &xmlns;
        }
        for (auto it = ns_scope.rbegin(); it != ns_scope.rend(); ++it)
            if (it->first == prefix) return &it->second;
        return nullptr;
    }

    /// The attribute value at the cursor after its opening quote.
    bool parse_attr_value(i32 quote, std::u16string* out) {
        const usize base_frames = frames.size();
        const Pos value_pos = here();
        for (;;) {
            const i32 c = peek();
            if (c < 0) {
                if (err) return false;
                if (frames.size() > base_frames) {
                    frames.pop_back();
                    continue;
                }
                // Reported where the value starts (unclosed_attr).
                return fail(cur().src->decode_error ? cur().src->decode_error : MX_E_INPUTEND, value_pos);
            }
            if (c == quote && frames.size() == base_frames) {
                advance();
                return true;
            }
            if (c == '<') return fail(WC_E_LESSTHAN, here());  // err_lt_in_attr, ent_lt_attr
            if (c == '&') {
                if (peek(1) == '#') {
                    if (!parse_char_ref(out)) return false;
                } else if (parse_entity_ref(out, true) == RefResult::Failed) {
                    return false;
                }
                continue;
            }
            usize n = 0;
            const Pos p = here();
            const u32 cp = cp_at(0, &n);
            if (!is_xml_char(cp)) return fail(WC_E_XMLCHARACTER, p);
            if (cp == '\r') {
                advance();
                if (peek() == '\n') advance();
                out->push_back(u' ');
            } else if (cp == '\n' || cp == '\t') {
                advance();
                out->push_back(u' ');
            } else {
                for (usize i = 0; i < n; ++i) out->push_back(static_cast<char16_t>(peek(i)));
                advance(n);
            }
        }
    }

    static std::u16string normalize_tokens(std::u16string_view v) {
        std::u16string out;
        bool space = false;
        for (char16_t ch : v) {
            if (ch == u' ') {
                space = !out.empty();
                continue;
            }
            if (space) out.push_back(u' ');
            space = false;
            out.push_back(ch);
        }
        return out;
    }

    bool tokenized_attr(std::u16string_view element, std::u16string_view qname) const {
        for (const auto& [el, decls] : att_decls)
            if (el == element)
                for (const auto& d : decls)
                    if (d.qname == qname) return d.tokenized;
        return false;
    }

    /// The namespace-declaration checks made when an attribute's closing
    /// quote is read (err_empty_ns_prefix, err_xml_space, err_xmlns_prefix,
    /// err_xml_prefix_uri, xmlns_uri_reserved, xmlns_ns_reserved).
    bool check_attr(const Attr& a, Pos after) {
        if (a.qname == u"xmlns" || a.prefix == u"xmlns") {
            const bool is_default = a.qname == u"xmlns";
            if (!is_default && a.local == u"xmlns") return fail(NC_E_XMLNSPREFIXRESERVED, after);
            if (!is_default && a.local == u"xml") {
                if (a.value != kXmlNs) return fail(NC_E_XMLPREFIXRESERVED, after);
                return true;
            }
            if (a.value == kXmlNs) return fail(NC_E_XMLURIRESERVED, after);
            if (a.value == kXmlnsNs) return fail(NC_E_XMLNSURIRESERVED, after);
            if (!is_default && a.value.empty()) return fail(NC_E_EMPTYURI, after);
        }
        if (a.qname == u"xml:space" && a.value != u"default" && a.value != u"preserve")
            return fail(WC_E_INVALIDXMLSPACE, after);
        return true;
    }

    bool parse_element() {
        advance();
        const Pos name_pos = here();
        if (stack.empty() && seen_root && !fragment_rules()) {
            // A second root (err_two_roots, doc_level): reported at its name.
            if (peek() >= 0 && peek() != '/') return fail(WC_E_ROOTELEMENT, name_pos);
        }
        if (max_depth > 0 && static_cast<i64>(stack.size()) >= max_depth)
            return fail(SC_E_MAXELEMENTDEPTH, name_pos);  // maxdepth
        OpenElement el;
        if (!parse_name(&el.qname, true, &el.prefix, &el.local)) return false;
        std::vector<Attr> attrs;
        bool empty = false;
        for (;;) {
            const bool ws = skip_ws();
            const i32 c = peek();
            if (c < 0) return err ? false : fail_eof();
            if (c == '>') {
                advance();
                break;
            }
            if (c == '/') {
                advance();
                if (peek() != '>') {
                    if (peek() < 0) return err ? false : fail_eof();
                    return fail(WC_E_GREATERTHAN, here());
                }
                advance();
                empty = true;
                break;
            }
            if (!ws) return fail(WC_E_WHITESPACE, here());  // attr_nows
            Attr a;
            a.pos = here();
            if (!parse_name(&a.qname, true, &a.prefix, &a.local)) return false;
            skip_ws();
            if (peek() != '=') {
                if (peek() < 0) return err ? false : fail_eof();
                return fail(WC_E_EQUAL, here());  // err_no_eq
            }
            advance();
            skip_ws();
            const i32 q = peek();
            if (q != '"' && q != '\'') {
                if (q < 0) return err ? false : fail_eof();
                return fail(WC_E_QUOTE, here());  // err_unquoted
            }
            advance();
            if (!parse_attr_value(q, &a.value)) return false;
            if (tokenized_attr(el.qname, a.qname)) a.value = normalize_tokens(a.value);
            a.is_xmlns = a.qname == u"xmlns" || a.prefix == u"xmlns";
            if (!check_attr(a, here())) return false;
            attrs.push_back(std::move(a));
        }
        const Pos end_pos = here();
        for (usize i = 0; i < attrs.size(); ++i)
            for (usize j = i + 1; j < attrs.size(); ++j)
                if (attrs[i].qname == attrs[j].qname) return fail(WC_E_UNIQUEATTRIBUTE, end_pos);  // err_dupattr
        // DTD defaults for attributes not given: namespace declarations
        // first (attlist_xmlns_default; the order among defaults differs
        // between the x86 and x64 recordings, so it is not a contract).
        for (const auto& [element, defaults] : att_defaults) {
            if (element != el.qname) continue;
            std::vector<Attr> ns_defaults, other_defaults;
            for (const AttDefault& d : defaults) {
                bool given = false;
                for (const Attr& a : attrs) given = given || a.qname == d.qname;
                if (given) continue;
                Attr a;
                a.qname = d.qname;
                const auto colon = d.qname.find(u':');
                if (colon != std::u16string::npos) {
                    a.prefix = d.qname.substr(0, colon);
                    a.local = d.qname.substr(colon + 1);
                } else {
                    a.local = d.qname;
                }
                a.value = d.tokenized ? normalize_tokens(d.value) : d.value;
                a.pos = d.pos;
                a.is_default = true;
                a.is_xmlns = a.qname == u"xmlns" || a.prefix == u"xmlns";
                (a.is_xmlns ? ns_defaults : other_defaults).push_back(std::move(a));
            }
            std::reverse(ns_defaults.begin(), ns_defaults.end());
            std::reverse(other_defaults.begin(), other_defaults.end());
            for (auto& a : ns_defaults) attrs.push_back(std::move(a));
            for (auto& a : other_defaults) attrs.push_back(std::move(a));
        }
        // Namespace scope.
        el.ns_mark = ns_scope.size();
        for (const Attr& a : attrs) {
            if (!a.is_xmlns) continue;
            ns_scope.emplace_back(a.qname == u"xmlns" ? std::u16string() : a.local, a.value);
        }
        const std::u16string* ens = lookup_ns(el.prefix);
        if (!ens) {
            if (!el.prefix.empty()) {
                ns_scope.resize(el.ns_mark);
                return fail(NC_E_UNDECLAREDPREFIX, end_pos);  // err_undeclared_prefix
            }
        } else {
            el.ns = *ens;
        }
        for (Attr& a : attrs) {
            if (a.is_xmlns) {
                a.ns = kXmlnsNs;
                continue;
            }
            if (a.prefix.empty()) continue;
            const std::u16string* ans = lookup_ns(a.prefix);
            if (!ans) {
                ns_scope.resize(el.ns_mark);
                return fail(NC_E_UNDECLAREDPREFIX, end_pos);
            }
            a.ns = *ans;
        }
        for (usize i = 0; i < attrs.size(); ++i)
            for (usize j = i + 1; j < attrs.size(); ++j)
                if (attrs[i].local == attrs[j].local && attrs[i].ns == attrs[j].ns && !attrs[i].ns.empty()) {
                    ns_scope.resize(el.ns_mark);
                    return fail(WC_E_UNIQUEATTRIBUTE, end_pos);  // dup_expanded
                }
        node.type = XmlNodeType_Element;
        node.pos = name_pos;
        node.depth = static_cast<u32>(stack.size());
        node.prefix = el.prefix;
        node.local = el.local;
        node.qname = el.qname;
        node.ns = el.ns;
        node.empty = empty;
        node.attrs = std::move(attrs);
        seen_root = true;
        state = DocState::Content;
        stack.push_back(std::move(el));
        if (empty) pending_pop = true;
        return true;
    }

    bool parse_end_tag() {
        advance(2);
        const Pos name_pos = here();
        std::u16string qname;
        if (!parse_name(&qname, true)) return false;
        skip_ws();
        if (peek() != '>') {
            if (peek() < 0) return err ? false : fail_eof();
            return fail(WC_E_GREATERTHAN, here());
        }
        if (qname != stack.back().qname) return fail(WC_E_ELEMENTMATCH, name_pos);  // err_mismatch
        advance();
        const OpenElement& el = stack.back();
        node.type = XmlNodeType_EndElement;
        node.pos = name_pos;
        // An end tag is reported one level deeper than its start tag.
        node.depth = static_cast<u32>(stack.size());
        node.prefix = el.prefix;
        node.local = el.local;
        node.qname = el.qname;
        node.ns = el.ns;
        pending_pop = true;
        return true;
    }

    // --------------------------------------------------------------- DTD
    bool expect_ws() {
        if (skip_ws()) return true;
        if (peek() < 0) return err ? false : fail_eof();
        return fail(WC_E_WHITESPACE, here());
    }

    bool parse_quoted_raw(std::u16string* out, Pos* content_pos, u32 bad_char_error, bool pubid) {
        const i32 q = peek();
        if (q != '"' && q != '\'') {
            if (q < 0) return err ? false : fail_eof();
            return fail(WC_E_QUOTE, here());
        }
        advance();
        *content_pos = here();
        out->clear();
        for (;;) {
            const i32 c = peek();
            if (c < 0) return err ? false : fail_eof();
            if (c == q) break;
            if (pubid && !is_pubid_char(static_cast<u32>(c))) return fail(bad_char_error, here());
            out->push_back(static_cast<char16_t>(c));
            advance();
        }
        advance();
        return true;
    }

    /// ExternalID: SYSTEM "sys" | PUBLIC "pub" "sys" (@p allow_public_only
    /// for NOTATION).
    bool parse_external_id(std::u16string* pub, std::u16string* sys, bool allow_public_only, bool* found,
                           Pos* keyword_pos, bool* is_public = nullptr) {
        *found = false;
        if (is_public) *is_public = false;
        *keyword_pos = here();
        Pos p;
        if (match(u"SYSTEM")) {
            advance(6);
            if (!expect_ws()) return false;
            if (!parse_quoted_raw(sys, &p, WC_E_SYSTEMID, false)) return false;
            *found = true;
            return true;
        }
        if (match(u"PUBLIC")) {
            if (is_public) *is_public = true;
            advance(6);
            if (!expect_ws()) return false;
            if (!parse_quoted_raw(pub, &p, WC_E_PUBLICID, true)) return false;
            const bool ws = skip_ws();
            if (peek() == '"' || peek() == '\'') {
                if (!ws) return fail(WC_E_WHITESPACE, here());
                if (!parse_quoted_raw(sys, &p, WC_E_SYSTEMID, false)) return false;
            } else if (!allow_public_only) {
                if (peek() < 0) return err ? false : fail_eof();
                return fail(WC_E_QUOTE, here());
            }
            *found = true;
            return true;
        }
        return true;
    }

    /// EntityValue: char refs and PE refs expanded at declaration; general
    /// entity references kept (XML 1.0 4.5).
    bool parse_entity_value(std::u16string* out, Pos* content_pos) {
        const i32 q = peek();
        if (q != '"' && q != '\'') {
            if (q < 0) return err ? false : fail_eof();
            return fail(WC_E_QUOTE, here());
        }
        advance();
        *content_pos = here();
        const usize base_frames = frames.size();
        for (;;) {
            const i32 c = peek();
            if (c < 0) {
                if (err) return false;
                if (frames.size() > base_frames) {
                    frames.pop_back();
                    continue;
                }
                return fail_eof();
            }
            if (c == q && frames.size() == base_frames) {
                advance();
                return true;
            }
            if (c == '%') {
                advance();
                const Pos name_pos = here();
                std::u16string name;
                if (!parse_name(&name, false)) return false;
                // In the internal subset a PE reference may only appear
                // between declarations (pe_inside).
                if (frames.size() == 1) return fail(WC_E_PESINTERNALSUBSET, name_pos);
                if (peek() != ';') return fail(WC_E_SEMICOLON, here());
                advance();
                const EntityDecl* e = find_entity(name, true);
                if (!e) return fail(WC_E_UNDECLAREDENTITY, name_pos);
                if (!e->external) frames.push_back(Frame{text_source(e->value, e->value_pos), 0, u"%" + name});
                continue;
            }
            if (c == '&' && peek(1) == '#') {
                if (!parse_char_ref(out)) return false;
                continue;
            }
            if (!append_char(out, true)) return false;
        }
    }

    bool parse_markup_decl() {
        // At "<!"; the keyword decides.
        if (match(u"<!ENTITY")) return parse_entity_decl();
        if (match(u"<!ATTLIST")) return parse_attlist_decl();
        if (match(u"<!ELEMENT")) return parse_element_decl();
        if (match(u"<!NOTATION")) return parse_notation_decl();
        if (peek(2) < 0) return err ? false : fail_eof();
        return fail(WC_E_SYNTAX, at(peek(2) == '[' ? 3 : 2));  // dtd_condsect
    }

    bool finish_decl(u32 error) {
        skip_ws();
        if (peek() != '>') {
            if (peek() < 0) return err ? false : fail_eof();
            return fail(error, here());
        }
        advance();
        return true;
    }

    bool parse_entity_decl() {
        advance(8);
        if (!expect_ws()) return false;
        bool parameter = false;
        if (peek() == '%') {
            parameter = true;
            advance();
            if (!expect_ws()) return false;
        }
        EntityDecl e;
        e.parameter = parameter;
        if (!parse_name(&e.name, false)) return false;
        if (!expect_ws()) return false;  // dtd_bad_entity
        if (peek() == '%' && frames.size() == 1) {
            // Reported after the reference (pe_inside).
            advance();
            std::u16string pe;
            if (!parse_name(&pe, false)) return false;
            if (peek() == ';') advance();
            return fail(WC_E_PESINTERNALSUBSET, here());
        }
        if (peek() == '"' || peek() == '\'') {
            if (!parse_entity_value(&e.value, &e.value_pos)) return false;
        } else {
            bool found = false;
            Pos kw;
            if (!parse_external_id(&e.public_id, &e.system_id, false, &found, &kw)) return false;
            if (!found) return fail(WC_E_DECLENTITY, here());
            e.external = true;
            const bool ws = skip_ws();
            if (match(u"NDATA")) {
                if (!ws || parameter) return fail(WC_E_DECLENTITY, here());
                advance(5);
                if (!expect_ws()) return false;
                std::u16string notation;
                if (!parse_name(&notation, false)) return false;
                e.unparsed = true;
            }
        }
        if (!finish_decl(WC_E_DECLENTITY)) return false;
        if (!find_entity(e.name, e.parameter)) entities.push_back(std::move(e));  // first wins
        return true;
    }

    bool parse_attlist_decl() {
        advance(9);
        if (!expect_ws()) return false;
        std::u16string element;
        if (!parse_name(&element, false)) return false;
        for (;;) {
            const bool ws = skip_ws();
            if (peek() == '>') {
                advance();
                return true;
            }
            if (peek() < 0) return err ? false : fail_eof();
            if (!ws) return fail(WC_E_WHITESPACE, here());
            AttDefault d;
            d.pos = here();
            if (!parse_name(&d.qname, false)) return false;
            if (!expect_ws()) return false;
            static constexpr const char16_t* kTypes[] = {u"CDATA", u"IDREFS", u"IDREF", u"ID", u"ENTITIES",
                                                         u"ENTITY", u"NMTOKENS", u"NMTOKEN", u"NOTATION"};
            bool typed = false;
            for (const char16_t* t : kTypes) {
                const std::u16string_view tv(t);
                if (match(tv) && !is_name_char(static_cast<u32>(std::max(peek(tv.size()), 0)))) {
                    advance(tv.size());
                    d.tokenized = tv != u"CDATA";
                    typed = true;
                    if (tv == u"NOTATION") {
                        if (!expect_ws()) return false;
                        if (!skip_group()) return false;
                    }
                    break;
                }
            }
            if (!typed) {
                if (peek() != '(') return fail(WC_E_DECLATTLIST, here());  // dtd_bad_attlist
                if (!skip_group()) return false;
                d.tokenized = true;
            }
            if (!expect_ws()) return false;
            bool has_default = true;
            if (match(u"#REQUIRED")) {
                advance(9);
                has_default = false;
            } else if (match(u"#IMPLIED")) {
                advance(8);
                has_default = false;
            } else {
                if (match(u"#FIXED")) {
                    advance(6);
                    if (!expect_ws()) return false;
                }
                const i32 q = peek();
                if (q != '"' && q != '\'') {
                    if (q < 0) return err ? false : fail_eof();
                    return fail(WC_E_DECLATTLIST, here());
                }
                advance();
                if (!parse_attr_value(q, &d.value)) return false;
            }
            // Record the declared type; the first declaration of an
            // attribute is binding.
            auto& decls = [&]() -> std::vector<AttDecl>& {
                for (auto& [el, v] : att_decls)
                    if (el == element) return v;
                att_decls.emplace_back(element, std::vector<AttDecl>{});
                return att_decls.back().second;
            }();
            bool known = false;
            for (const auto& x : decls) known = known || x.qname == d.qname;
            if (known) continue;
            decls.push_back(AttDecl{d.qname, d.tokenized});
            if (has_default) {
                auto& defs = [&]() -> std::vector<AttDefault>& {
                    for (auto& [el, v] : att_defaults)
                        if (el == element) return v;
                    att_defaults.emplace_back(element, std::vector<AttDefault>{});
                    return att_defaults.back().second;
                }();
                defs.push_back(std::move(d));
            }
        }
    }

    /// A parenthesized group (content model or enumeration), nested.
    bool skip_group() {
        if (peek() != '(') return fail(WC_E_LEFTPAREN, here());
        i32 depth = 0;
        for (;;) {
            const i32 c = peek();
            if (c < 0) return err ? false : fail_eof();
            if (c == '>') return fail(WC_E_SYNTAX, here());
            advance();
            if (c == '(') ++depth;
            if (c == ')' && --depth == 0) break;
        }
        const i32 c = peek();
        if (c == '?' || c == '*' || c == '+') advance();
        return true;
    }

    bool parse_element_decl() {
        advance(9);
        if (!expect_ws()) return false;  // dtd_bad_decl
        std::u16string name;
        if (!parse_name(&name, false)) return false;
        if (!expect_ws()) return false;
        if (match(u"EMPTY")) advance(5);
        else if (match(u"ANY")) advance(3);
        else if (peek() == '(') {
            if (!skip_group()) return false;
        } else {
            if (peek() < 0) return err ? false : fail_eof();
            return fail(WC_E_DECLELEMENT, here());
        }
        return finish_decl(WC_E_DECLELEMENT);
    }

    bool parse_notation_decl() {
        advance(10);
        if (!expect_ws()) return false;
        std::u16string name;
        if (!parse_name(&name, false)) return false;
        if (!expect_ws()) return false;  // dtd_bad_notation
        std::u16string pub, sys;
        bool found = false;
        Pos kw;
        if (!parse_external_id(&pub, &sys, true, &found, &kw)) return false;
        if (!found) return fail(WC_E_DECLNOTATION, here());
        return finish_decl(WC_E_DECLNOTATION);
    }

    /// Declarations until "]" (internal) or the end of an external subset.
    bool parse_subset(bool internal) {
        const usize base_frames = frames.size();
        for (;;) {
            skip_ws();
            const i32 c = peek();
            if (c < 0) {
                if (err) return false;
                if (frames.size() > base_frames) {
                    frames.pop_back();
                    continue;
                }
                if (!internal) return true;
                return fail_eof();  // dtd_unclosed
            }
            if (internal && c == ']' && frames.size() == base_frames) return true;
            if (c == '%') {
                advance();
                const Pos name_pos = here();
                std::u16string name;
                if (!parse_name(&name, false)) return false;
                if (peek() != ';') {
                    if (peek() < 0) return err ? false : fail_eof();
                    return fail(WC_E_SEMICOLON, here());
                }
                advance();
                const EntityDecl* e = find_entity(name, true);
                if (!e) return fail(WC_E_UNDECLAREDENTITY, name_pos);
                if (entity_active(u"%" + name)) return fail(WC_E_NORECURSION, name_pos);
                if (!e->external) {
                    frames.push_back(Frame{text_source(e->value, e->value_pos), 0, u"%" + name});
                    continue;
                }
                if (!owner->m_resolver) continue;
                std::optional<ReaderInput> resolved;
                const u32 hr = owner->m_resolver(input.base_uri, e->public_id, e->system_id, &resolved);
                if (static_cast<i32>(hr) < 0) return fail(hr, here());
                if (!resolved) continue;
                bool fixed = false;
                frames.push_back(Frame{open_source(*resolved, &fixed), 0, u"%" + name});
                skip_text_decl();
                if (err) return false;
                continue;  // pe_external
            }
            if (match(u"<!--")) {
                advance(4);
                const Pos content = here();
                for (;;) {
                    if (peek() < 0) return err ? false : fail(WC_E_COMMENT, content);
                    if (match(u"--")) {
                        if (peek(2) != '>') return fail(WC_E_COMMENT, here());
                        advance(3);
                        break;
                    }
                    advance();
                }
                continue;
            }
            if (match(u"<?")) {
                advance(2);
                std::u16string target;
                if (!parse_name(&target, false)) return false;
                while (!match(u"?>")) {
                    if (peek() < 0) return err ? false : fail_eof();
                    advance();
                }
                advance(2);
                continue;
            }
            if (match(u"<!")) {
                if (!parse_markup_decl()) return false;
                continue;
            }
            return fail(WC_E_SYNTAX, here());
        }
    }

    bool parse_doctype() {
        advance(9);
        if (!expect_ws()) return false;
        node.type = XmlNodeType_DocumentType;
        node.pos = here();
        if (!parse_name(&node.local, false)) return false;
        node.qname = node.local;
        const bool ws = skip_ws();
        std::u16string pub, sys;
        bool found = false;
        bool is_public = false;
        Pos kw;
        if (ws) {
            if (!parse_external_id(&pub, &sys, false, &found, &kw, &is_public)) return false;
            if (found) {
                // Both attributes carry the first keyword's position
                // (dtd_public).
                if (is_public) {
                    Attr a;
                    a.local = a.qname = u"PUBLIC";
                    a.value = pub;
                    a.pos = kw;
                    node.attrs.push_back(std::move(a));
                }
                Attr sa;
                sa.local = sa.qname = u"SYSTEM";
                sa.value = sys;
                sa.pos = kw;
                node.attrs.push_back(std::move(sa));
            }
            skip_ws();
        }
        if (peek() == '[') {
            advance();
            const usize subset_start = cur().pos;
            if (!parse_subset(true)) return false;
            node.value = cur().src->chars.substr(subset_start, cur().pos - subset_start);
            advance();
            skip_ws();
        }
        if (peek() != '>') {
            if (peek() < 0) return err ? false : fail_eof();
            return fail(WC_E_GREATERTHAN, here());
        }
        advance();
        // The external subset, through the resolver (ext_dtd), before the
        // DOCTYPE node is returned.
        if (found && !sys.empty() && owner->m_resolver) {
            std::optional<ReaderInput> resolved;
            const u32 hr = owner->m_resolver(input.base_uri, pub, sys, &resolved);
            if (static_cast<i32>(hr) < 0) return fail(hr, here());
            if (resolved) {
                bool fixed = false;
                frames.push_back(Frame{open_source(*resolved, &fixed), 0, u"%[dtd]"});
                skip_text_decl();
                if (err) return false;
                if (!parse_subset(false)) return false;
                frames.pop_back();
            }
        }
        seen_doctype = true;
        state = DocState::Prolog;
        node.depth = 0;
        return true;
    }

};

// ===================================================================== API

ReaderEngine::ReaderEngine() : m_impl(std::make_unique<Impl>()) { m_impl->owner = this; }
ReaderEngine::~ReaderEngine() = default;

void ReaderEngine::set_input(ReaderInput input) {
    m_impl->reset_parse();
    m_impl->input = std::move(input);
    m_impl->has_input = true;
    m_impl->closed = false;
    ++m_serial;
    m_attr = -1;
}

void ReaderEngine::clear_input() {
    m_impl->reset_parse();
    m_impl->input = ReaderInput{};
    m_impl->has_input = false;
    // ReadState after SetInput(NULL) is Initial (closed state=0), not the
    // Closed of a reader that never had input.
    m_impl->closed = false;
    ++m_serial;
    m_attr = -1;
}

bool ReaderEngine::has_input() const noexcept { return m_impl->has_input; }

u32 ReaderEngine::get_property(u32 property, i64* value) const {
    const Impl& d = *m_impl;
    switch (property) {
        case XmlReaderProperty_ConformanceLevel: *value = d.conformance; return 0;
        case XmlReaderProperty_RandomAccess: *value = d.random_access; return 0;
        case XmlReaderProperty_DtdProcessing: *value = d.dtd_processing; return 0;
        case XmlReaderProperty_MaxElementDepth: *value = d.max_depth; return 0;
        case XmlReaderProperty_MaxEntityExpansion: *value = d.max_entity_expansion; return 0;
        case XmlReaderProperty_ReadState: {
            if (d.closed) *value = XmlReadState_Closed;
            else if (d.state == DocState::Error) *value = XmlReadState_Error;
            else if (d.state == DocState::Eof) *value = XmlReadState_EndOfFile;
            else if (d.has_input && d.started) *value = XmlReadState_Interactive;
            else *value = XmlReadState_Initial;
            return 0;
        }
        default: return E_NOTIMPL;
    }
}

u32 ReaderEngine::set_property(u32 property, i64 value) {
    Impl& d = *m_impl;
    if (property == XmlReaderProperty_ReadState) return E_ACCESSDENIED;
    if (property > XmlReaderProperty_MaxEntityExpansion) return E_NOTIMPL;
    if (d.has_input) return E_ACCESSDENIED;  // setprop-after-input
    switch (property) {
        case XmlReaderProperty_ConformanceLevel:
            if (value < 0 || value > XmlConformanceLevel_Document) return E_INVALIDARG;
            d.conformance = value;
            return 0;
        case XmlReaderProperty_RandomAccess: d.random_access = value != 0; return 0;
        case XmlReaderProperty_DtdProcessing:
            if (value < 0 || value > DtdProcessing_Parse) return E_INVALIDARG;
            d.dtd_processing = value;
            return 0;
        case XmlReaderProperty_MaxElementDepth: d.max_depth = value; return 0;
        case XmlReaderProperty_MaxEntityExpansion: d.max_entity_expansion = value; return 0;
        default: return 0;  // MultiLanguage / XmlResolver: kept by the COM object
    }
}

u32 ReaderEngine::read(u32* type) { return m_impl->read(type); }

namespace {
bool interactive(const ReaderEngine::Impl& d) {
    return d.has_input && d.state != DocState::Error && d.state != DocState::Eof && d.node.type != XmlNodeType_None;
}
} // namespace

u32 ReaderEngine::node_type(u32* type) {
    const Impl& d = *m_impl;
    if (d.state == DocState::Error && d.has_input) {
        *type = XmlNodeType_None;
        return d.err;
    }
    if (!interactive(d)) {
        *type = XmlNodeType_None;
        return 1;
    }
    *type = m_attr >= 0 ? static_cast<u32>(XmlNodeType_Attribute) : d.node.type;
    return 0;
}

u32 ReaderEngine::move_to_first_attribute() {
    const Impl& d = *m_impl;
    if (!interactive(d) || d.node.attrs.empty()) return 1;
    m_attr = 0;
    return 0;
}

u32 ReaderEngine::move_to_next_attribute() {
    const Impl& d = *m_impl;
    if (!interactive(d) || d.node.attrs.empty()) return 1;
    if (m_attr + 1 >= static_cast<i32>(d.node.attrs.size())) return 1;
    ++m_attr;
    return 0;
}

u32 ReaderEngine::move_to_attribute_by_name(std::u16string_view local, std::u16string_view ns) {
    const Impl& d = *m_impl;
    if (!interactive(d)) return 1;
    for (usize i = 0; i < d.node.attrs.size(); ++i) {
        const Attr& a = d.node.attrs[i];
        if (a.local == local && a.ns == ns) {
            m_attr = static_cast<i32>(i);
            return 0;
        }
    }
    return 1;
}

u32 ReaderEngine::move_to_element() {
    if (m_attr < 0) return 1;
    m_attr = -1;
    return 0;
}

namespace {
const Attr* current_attr(const ReaderEngine::Impl& d, i32 index) {
    if (index < 0 || static_cast<usize>(index) >= d.node.attrs.size()) return nullptr;
    return &d.node.attrs[static_cast<usize>(index)];
}
} // namespace

u32 ReaderEngine::get_prefix(std::u16string_view* out) {
    const Attr* a = current_attr(*m_impl, m_attr);
    *out = a ? std::u16string_view(a->prefix) : std::u16string_view(m_impl->node.prefix);
    return 0;
}
u32 ReaderEngine::get_local_name(std::u16string_view* out) {
    const Attr* a = current_attr(*m_impl, m_attr);
    *out = a ? std::u16string_view(a->local) : std::u16string_view(m_impl->node.local);
    return 0;
}
u32 ReaderEngine::get_qualified_name(std::u16string_view* out) {
    const Attr* a = current_attr(*m_impl, m_attr);
    *out = a ? std::u16string_view(a->qname) : std::u16string_view(m_impl->node.qname);
    return 0;
}
u32 ReaderEngine::get_namespace_uri(std::u16string_view* out) {
    const Attr* a = current_attr(*m_impl, m_attr);
    *out = a ? std::u16string_view(a->ns) : std::u16string_view(m_impl->node.ns);
    return 0;
}

u32 ReaderEngine::get_value(std::u16string_view* out) {
    Impl& d = *m_impl;
    if (d.has_input && d.state == DocState::Error) {
        *out = {};
        return d.err;
    }
    if (const Attr* a = current_attr(d, m_attr)) {
        *out = a->value;
        return 0;
    }
    if (d.node.deferred_error) {
        d.fail(d.node.deferred_error, d.node.deferred_pos);
        d.state = DocState::Error;
        d.node = Node{};
        m_attr = -1;
        *out = {};
        return d.err | 0;  // the caller reports a NULL pointer here
    }
    d.node.value_returned = true;
    *out = std::u16string_view(d.node.value).substr(std::min(d.node.chunk_offset, d.node.value.size()));
    return 0;
}

u32 ReaderEngine::get_base_uri(std::u16string_view* out) {
    *out = m_impl->input.base_uri;
    return 0;
}

u32 ReaderEngine::read_value_chunk(char16_t* buffer, u32 capacity, u32* read, bool* wrote_read) {
    Impl& d = *m_impl;
    // The count is always stored: 0 when nothing is read (chunk-noinput,
    // chunk-element, chunk-zero).
    *wrote_read = true;
    *read = 0;
    if (d.has_input && d.state == DocState::Error) return d.err;
    if (!interactive(d)) return 1;
    if (capacity == 0) return 0;
    const Attr* a = current_attr(d, m_attr);
    const u32 t = d.node.type;
    if (!a && t != XmlNodeType_Text && t != XmlNodeType_CDATA && t != XmlNodeType_Comment &&
        t != XmlNodeType_Whitespace && t != XmlNodeType_ProcessingInstruction && t != XmlNodeType_DocumentType)
        return 1;
    if (!a && d.node.deferred_error) {
        std::u16string_view ignored;
        return get_value(&ignored);
    }
    if (a || d.node.value_returned || d.node.chunk_offset >= d.node.value.size()) {
        // An attribute's value, or one GetValue already returned, has no
        // chunks left (chunks: "chunk hr=00000001 got=0").
        *read = 0;
        return 1;
    }
    const usize n = std::min<usize>(capacity, d.node.value.size() - d.node.chunk_offset);
    std::copy_n(d.node.value.data() + d.node.chunk_offset, n, buffer);
    d.node.chunk_offset += n;
    *read = static_cast<u32>(n);
    return 0;
}

bool ReaderEngine::is_default() {
    const Attr* a = current_attr(*m_impl, m_attr);
    return a && a->is_default;
}

bool ReaderEngine::is_empty_element() {
    return interactive(*m_impl) && m_attr < 0 && m_impl->node.type == XmlNodeType_Element && m_impl->node.empty;
}

u32 ReaderEngine::line_number(u32* out) {
    const Impl& d = *m_impl;
    if (d.has_input && d.state == DocState::Error) {
        *out = d.err_pos.line;
        return 0;
    }
    if (!interactive(d)) {
        *out = 0;
        return 1;
    }
    const Attr* a = current_attr(d, m_attr);
    *out = a ? a->pos.line : d.node.pos.line;
    return 0;
}

u32 ReaderEngine::line_position(u32* out) {
    const Impl& d = *m_impl;
    if (d.has_input && d.state == DocState::Error) {
        *out = d.err_pos.col;
        return 0;
    }
    if (!interactive(d)) {
        *out = 0;
        return 1;
    }
    const Attr* a = current_attr(d, m_attr);
    *out = a ? a->pos.col : d.node.pos.col;
    return 0;
}

u32 ReaderEngine::attribute_count(u32* out) {
    *out = interactive(*m_impl) ? static_cast<u32>(m_impl->node.attrs.size()) : 0;
    return 0;
}

u32 ReaderEngine::depth(u32* out) {
    const Impl& d = *m_impl;
    if (!interactive(d)) {
        *out = 0;
        return 0;
    }
    *out = d.node.depth + (m_attr >= 0 ? 1 : 0);
    return 0;
}

bool ReaderEngine::is_eof() const { return m_impl->has_input && m_impl->state == DocState::Eof; }

bool ReaderEngine::in_error_state() const { return m_impl->has_input && m_impl->state == DocState::Error; }

u32 ReaderEngine::prefix(std::u16string* out) {
    std::u16string_view v;
    const u32 hr = get_prefix(&v);
    out->assign(v);
    return hr;
}
u32 ReaderEngine::local_name(std::u16string* out) {
    std::u16string_view v;
    const u32 hr = get_local_name(&v);
    out->assign(v);
    return hr;
}
u32 ReaderEngine::namespace_uri(std::u16string* out) {
    std::u16string_view v;
    const u32 hr = get_namespace_uri(&v);
    out->assign(v);
    return hr;
}
u32 ReaderEngine::qualified_name(std::u16string* out) {
    std::u16string_view v;
    const u32 hr = get_qualified_name(&v);
    out->assign(v);
    return hr;
}
u32 ReaderEngine::value(std::u16string* out) {
    std::u16string_view v;
    const u32 hr = get_value(&v);
    out->assign(v);
    return hr;
}

} // namespace vitreo::winapi::xmllite
