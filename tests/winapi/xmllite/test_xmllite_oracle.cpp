// SPDX-License-Identifier: LGPL-2.1-only
// XmlLite reader and writer engines against the Windows 11 recording.
//
// tools/oracle_probe/xmllite_probe.c ran the corpus in
// tests/oracle_data/xmllite_inputs.h on Windows (x86 and x64; the two
// recordings are identical except for DTD default-attribute order) and wrote
// tests/oracle_data/xmllite_probe{32,64}.expected. This test replays the
// same corpus through ReaderEngine / WriterEngine with the probe's exact
// printing and compares line by line. Lines about COM reference counts and
// QueryInterface calls are the COM layer's (test_xmllite_com.cpp) and are
// filtered out here.

#include "winapi/system/xmllite/xml_codec.hpp"
#include "winapi/system/xmllite/xml_reader.hpp"
#include "winapi/system/xmllite/xml_writer.hpp"
#include "winapi/system/xmllite/xmllite_constants.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../oracle_data/xmllite_inputs.h"

namespace {

using namespace vitreo;
using namespace vitreo::winapi::xmllite;

std::string g_out;

void outf(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_out += buf;
}

void put_w(const char16_t* s, u32 n) {
    g_out += '[';
    if (!s) {
        g_out += "NULL]";
        return;
    }
    for (u32 i = 0; i < n; ++i) {
        const char16_t c = s[i];
        if (c >= 0x20 && c < 0x7f && c != '\\' && c != ']') g_out += static_cast<char>(c);
        else if (c < 0x100) outf("\\x%02x", c);
        else outf("\\u%04x", c);
    }
    g_out += ']';
}

void put_bytes(const std::vector<u8>& b) {
    g_out += '[';
    for (u8 c : b) {
        if (c >= 0x20 && c < 0x7f && c != '\\' && c != ']') g_out += static_cast<char>(c);
        else outf("\\x%02x", c);
    }
    g_out += ']';
}

u32 wlen(const xl_char* s) {
    u32 n = 0;
    if (s) while (s[n]) ++n;
    return n;
}

/// The probe's LogStream for reading: whole buffer, S_FALSE on a short read.
ByteSource memory_source(std::vector<u8> data) {
    auto pos = std::make_shared<usize>(0);
    auto bytes = std::make_shared<std::vector<u8>>(std::move(data));
    return [pos, bytes](u8* buf, u32 cb, u32* got) -> u32 {
        const usize n = std::min<usize>(cb, bytes->size() - *pos);
        std::memcpy(buf, bytes->data() + *pos, n);
        *pos += n;
        *got = static_cast<u32>(n);
        return n < cb ? S_FALSE : S_OK;
    };
}

ReaderInput input_for_name(ByteSource src, std::u16string_view name, bool hint, std::u16string base) {
    return reader_input_for_name(std::move(src), name, hint, std::move(base));
}

ReaderInput input_for_codepage(ByteSource src, u32 cp, bool hint, std::u16string base) {
    return reader_input_for_codepage(std::move(src), cp, hint, std::move(base));
}

void str_getter(const char* tag, u32 hr, std::u16string_view v) {
    outf(" %s(%x,%u)=", tag, hr, static_cast<u32>(v.size()));
    put_w(v.data() ? v.data() : u"", static_cast<u32>(v.size()));
}

void dump_node(ReaderEngine& r, const char* tag) {
    u32 t = 0x5a, depth = 0xabc, line = 0xabc, pos = 0xabc, ac = 0xabc;
    const u32 ht = r.node_type(&t);
    const u32 hd = r.depth(&depth);
    const u32 hl = r.line_number(&line);
    const u32 hp = r.line_position(&pos);
    const u32 ha = r.attribute_count(&ac);
    outf("%s t=%d(%x) d=%u(%x) l=%u(%x) p=%u(%x) ac=%u(%x) empty=%d def=%d eof=%d", tag, t, ht, depth, hd, line, hl, pos,
         hp, ac, ha, r.is_empty_element() ? 1 : 0, r.is_default() ? 1 : 0, r.is_eof() ? 1 : 0);
    std::u16string_view v;
    u32 h = r.get_prefix(&v);
    str_getter("pfx", h, v);
    h = r.get_local_name(&v);
    str_getter("ln", h, v);
    h = r.get_qualified_name(&v);
    str_getter("qn", h, v);
    h = r.get_namespace_uri(&v);
    str_getter("ns", h, v);
    const bool was_error = r.in_error_state();
    h = r.get_value(&v);
    if (h != S_OK && !was_error) {
        outf(" v(%x,0)=", h);
        put_w(nullptr, 0);
    } else {
        str_getter("v", h, v);
    }
    h = r.get_base_uri(&v);
    str_getter("base", h, v);
    g_out += '\n';
}

void chunks(ReaderEngine& r) {
    for (int i = 0; i < 12; ++i) {
        char16_t buf[3] = {'#', '#', '#'};
        u32 got = 0xabc;
        bool wrote = false;
        const u32 h = r.read_value_chunk(buf, 3, &got, &wrote);
        outf("   chunk hr=%08x got=%u ", h, got);
        put_w(buf, got <= 3 ? got : 0);
        g_out += '\n';
        if (h != S_OK) break;
        if (i == 1) {
            std::u16string_view v;
            const u32 hv = r.get_value(&v);
            outf("   value-mid hr=%08x n=%u ", hv, hv == S_OK ? static_cast<u32>(v.size()) : 0xabcu);
            put_w(hv == S_OK ? (v.data() ? v.data() : u"") : nullptr, hv == S_OK ? static_cast<u32>(v.size()) : 0);
            g_out += '\n';
        }
    }
    std::u16string_view v;
    const u32 hv = r.get_value(&v);
    outf("   value-after hr=%08x n=%u ", hv, hv == S_OK ? static_cast<u32>(v.size()) : 0xabcu);
    put_w(hv == S_OK ? (v.data() ? v.data() : u"") : nullptr, hv == S_OK ? static_cast<u32>(v.size()) : 0);
    g_out += '\n';
}

void by_name(ReaderEngine& r) {
    static const std::pair<const char16_t*, const char16_t*> names[] = {
        {u"a", nullptr}, {u"a", u""}, {u"x", u"urn:p"}, {u"y", nullptr}, {u"y", u""},
        {u"p", u"http://www.w3.org/2000/xmlns/"}, {u"xmlns", u"http://www.w3.org/2000/xmlns/"},
        {u"zz", nullptr}, {u"z", u"urn:q"}};
    for (unsigned i = 0; i < std::size(names); ++i) {
        const u32 h = r.move_to_attribute_by_name(names[i].first, names[i].second ? names[i].second : u"");
        outf("   byname %u hr=%08x", i, h);
        if (h == S_OK) {
            std::u16string_view q;
            r.get_qualified_name(&q);
            g_out += ' ';
            put_w(q.data(), static_cast<u32>(q.size()));
        }
        g_out += '\n';
    }
    outf("   byname null hr=%08x\n", E_INVALIDARG);
    outf("   toelement hr=%08x\n", r.move_to_element());
}

void set_props(ReaderEngine& r, unsigned flags) {
    if (flags & XLR_DTD_PARSE) outf(" setprop dtd hr=%08x\n", r.set_property(XmlReaderProperty_DtdProcessing, 1));
    if ((flags & XLR_FRAGMENT) && (flags & XLR_DOCUMENT))
        outf(" setprop conf hr=%08x\n", r.set_property(XmlReaderProperty_ConformanceLevel, 0));
    else if (flags & XLR_FRAGMENT)
        outf(" setprop conf hr=%08x\n", r.set_property(XmlReaderProperty_ConformanceLevel, 1));
    else if (flags & XLR_DOCUMENT)
        outf(" setprop conf hr=%08x\n", r.set_property(XmlReaderProperty_ConformanceLevel, 2));
    if (flags & XLR_MAXDEPTH2) outf(" setprop depth hr=%08x\n", r.set_property(XmlReaderProperty_MaxElementDepth, 2));
    if (flags & XLR_MAXENT1) outf(" setprop maxent hr=%08x\n", r.set_property(XmlReaderProperty_MaxEntityExpansion, 1));
}

void run_reader_case(const xl_reader_case& c) {
    const unsigned len = c.len ? c.len : static_cast<unsigned>(std::strlen(c.bytes));
    ReaderEngine r;
    outf("CASE %s create=00000000\n", c.name);
    set_props(r, c.flags);
    auto src = memory_source(std::vector<u8>(c.bytes, c.bytes + len));
    ReaderInput in;
    if (c.flags & XLR_INPUT_CP) {
        in = input_for_codepage(src, c.codepage, (c.flags & XLR_HINT) != 0, u"urn:base");
        outf(" input_cp hr=00000000\n");
    } else if (c.flags & XLR_INPUT_NAME) {
        in = input_for_name(src, c.encoding_name, (c.flags & XLR_HINT) != 0, u"");
        outf(" input_name hr=00000000\n");
    } else {
        in.source = src;
    }
    r.set_input(std::move(in));
    outf(" setinput=00000000\n");
    for (int guard = 0; guard < 200; ++guard) {
        u32 t = 0x5a;
        u32 h = r.read(&t);
        if (h != S_OK) {
            i64 state = -7;
            r.get_property(XmlReaderProperty_ReadState, &state);
            u32 line = 0xabc, pos = 0xabc;
            r.line_number(&line);
            r.line_position(&pos);
            outf(" END hr=%08x t=%d state=%ld line=%u pos=%u eof=%d\n", h, t, static_cast<long>(state), line, pos,
                 r.is_eof() ? 1 : 0);
            dump_node(r, "  after");
            t = 0x5a;
            h = r.read(&t);
            outf(" again hr=%08x t=%d\n", h, t);
            break;
        }
        if ((c.flags & XLR_CHUNKS) && (t == XmlNodeType_Text || t == XmlNodeType_Comment ||
                                       t == XmlNodeType_Whitespace || t == XmlNodeType_CDATA)) {
            outf(" chunks-first t=%d\n", t);
            chunks(r);
        }
        dump_node(r, " N");
        if ((c.flags & XLR_BYNAME) && t == XmlNodeType_Element) by_name(r);
        u32 ha = r.move_to_first_attribute();
        if (ha != S_OK) outf("  first=%08x\n", ha);
        while (ha == S_OK) {
            dump_node(r, "  A");
            if (c.flags & XLR_CHUNKS) chunks(r);
            ha = r.move_to_next_attribute();
        }
        const u32 he = r.move_to_element();
        if (he != S_OK) outf("  toelement=%08x\n", he);
    }
    r.clear_input();
    i64 state = -7;
    r.get_property(XmlReaderProperty_ReadState, &state);
    outf(" closed state=%ld refs=?\n", static_cast<long>(state));
}

// ------------------------------------------------------------------ writer

std::vector<u8> to_utf16le(const xl_char* s) {
    std::vector<u8> b;
    for (u32 i = 0; i < wlen(s); ++i) {
        b.push_back(static_cast<u8>(s[i]));
        b.push_back(static_cast<u8>(s[i] >> 8));
    }
    return b;
}

std::unique_ptr<ReaderEngine> reader_on(const xl_char* xml) {
    auto r = std::make_unique<ReaderEngine>();
    r->set_input(input_for_codepage(memory_source(to_utf16le(xml)), 1200, true, u""));
    return r;
}

WStr ws(const xl_char* s) { return s ? WStr(std::u16string_view(s)) : WStr(); }

void run_writer() {
    const xl_writer_op_row* op = xl_writer_ops;
    while (op->op != XW_END) {
        const xl_writer_op_row* sc = op;
        WriterEngine w;
        outf("SCENARIO ");
        put_w(sc->s1, wlen(sc->s1));
        outf(" create=00000000\n");
        auto stream = std::make_shared<std::vector<u8>>();
        ByteSink sink = [stream](const u8* d, u32 cb, u32* written) -> u32 {
            stream->insert(stream->end(), d, d + cb);
            *written = cb;
            return S_OK;
        };
        WriterOutput out;
        out.sink = sink;
        bool have = sc->a != XWO_NONE;
        if (sc->a == XWO_CP) {
            outf(" output_cp hr=00000000\n");
            out = writer_output_for_codepage(sink, sc->b);
        } else if (sc->a == XWO_NAME) {
            outf(" output_name hr=00000000\n");
            out = writer_output_for_name(sink, sc->s2);
        }
        if (have) {
            w.set_output(out);
            outf(" setoutput=00000000\n");
        }
        ++op;
        int n = 0;
        while (op->op != XW_SCENARIO && op->op != XW_END) {
            const xl_writer_op_row* o = op++;
            u32 h = 0;
            i64 v = 0x5a5a;
            switch (o->op) {
                case XW_PROP: h = w.set_property(o->a, o->b); break;
                case XW_GETPROP: h = w.get_property(o->a, &v); break;
                case XW_OUTPUT: w.set_output(out); h = S_OK; break;
                case XW_OUTPUT_NULL: w.set_output(std::nullopt); h = S_OK; break;
                case XW_ATTRS_FROM_READER: {
                    auto r = reader_on(o->s1);
                    u32 t = 0;
                    while (r->read(&t) == S_OK && t != XmlNodeType_Element) {}
                    h = w.write_attributes(r.get(), o->b != 0);
                    break;
                }
                case XW_ATTR: h = w.write_attribute_string(ws(o->s1), ws(o->s2), ws(o->s3), ws(o->s4)); break;
                case XW_CDATA: h = w.write_cdata(ws(o->s1)); break;
                case XW_CHARENT: h = w.write_char_entity(static_cast<char16_t>(o->a)); break;
                case XW_CHARS: h = w.write_chars(o->a == ~0u ? nullptr : o->s1, o->a == ~0u ? 1 : o->a); break;
                case XW_COMMENT: h = w.write_comment(ws(o->s1)); break;
                case XW_DOCTYPE: h = w.write_doc_type(ws(o->s1), ws(o->s2), ws(o->s3), ws(o->s4)); break;
                case XW_ELSTRING: h = w.write_element_string(ws(o->s1), ws(o->s2), ws(o->s3), ws(o->s4)); break;
                case XW_ENDDOC: h = w.write_end_document(); break;
                case XW_ENDEL: h = w.write_end_element(); break;
                case XW_ENTREF: h = w.write_entity_ref(ws(o->s1)); break;
                case XW_FULLEND: h = w.write_full_end_element(); break;
                case XW_NAME: h = w.write_name(ws(o->s1)); break;
                case XW_NMTOKEN: h = w.write_nm_token(ws(o->s1)); break;
                case XW_NODE_FROM_READER:
                case XW_SHALLOW_FROM_READER: {
                    auto r = reader_on(o->s1);
                    u32 t = 0;
                    int k = 0;
                    h = S_OK;
                    while (r->read(&t) == S_OK && k++ < 50) {
                        const u32 hn = o->op == XW_NODE_FROM_READER ? w.write_node(r.get(), o->b != 0)
                                                                    : w.write_node_shallow(r.get(), o->b != 0);
                        u32 after = 0x5a;
                        r->node_type(&after);
                        outf("  node t=%d hr=%08x after=%d\n", t, hn, after);
                        if (o->op == XW_NODE_FROM_READER && hn == S_FALSE) break;
                    }
                    break;
                }
                case XW_PI: h = w.write_processing_instruction(ws(o->s1), ws(o->s2)); break;
                case XW_QNAME: h = w.write_qualified_name(ws(o->s1), ws(o->s2)); break;
                case XW_RAW: h = w.write_raw(ws(o->s1)); break;
                case XW_RAWCHARS: h = w.write_raw_chars(o->s1, o->a); break;
                case XW_STARTDOC: h = w.write_start_document(o->a); break;
                case XW_STARTEL: h = w.write_start_element(ws(o->s1), ws(o->s2), ws(o->s3)); break;
                case XW_STRING: h = w.write_string(ws(o->s1)); break;
                case XW_SURROGATE:
                    h = w.write_surrogate_char_entity(static_cast<char16_t>(o->a), static_cast<char16_t>(o->b));
                    break;
                case XW_WS: h = w.write_whitespace(ws(o->s1)); break;
                case XW_FLUSH: h = w.flush(); break;
                default: h = 0xdead; break;
            }
            outf(" op%d k=%d hr=%08x", n++, o->op, h);
            if (o->op == XW_GETPROP) outf(" v=%ld", static_cast<long>(v));
            outf(" w=%u\n", static_cast<u32>(stream->size()));
        }
        outf("  out n=%u ", static_cast<u32>(stream->size()));
        put_bytes(*stream);
        g_out += '\n';
        w.finish();
        outf("  final n=%u ", static_cast<u32>(stream->size()));
        put_bytes(*stream);
        g_out += '\n';
    }
}

void writer_lite() {
    WriterEngine w(true);
    outf("LITE create=00000000\n");
    auto stream = std::make_shared<std::vector<u8>>();
    WriterOutput out;
    out.sink = [stream](const u8* d, u32 cb, u32* written) -> u32 {
        stream->insert(stream->end(), d, d + cb);
        *written = cb;
        return S_OK;
    };
    w.set_output(out);
    outf("LITE setoutput=00000000\n");
    {
        i64 v = 0x5a5a;
        const u32 h = w.get_property(XmlWriterProperty_ConformanceLevel, &v);
        outf("LITE getprop conf=%08x v=%ld\n", h, static_cast<long>(v));
    }
    outf("LITE startdoc=%08x\n", w.write_start_document(0));
    outf("LITE start=%08x\n", w.lite_write_start_element(u"p:a"));
    outf("LITE attr=%08x\n", w.lite_write_attribute_string(u"x", WStr(std::u16string_view(u"1<", 2))));
    outf("LITE attr-dup=%08x\n", w.lite_write_attribute_string(u"x", WStr(std::u16string_view(u"2", 1))));
    outf("LITE attr-ns=%08x\n", w.lite_write_attribute_string(u"q:y", WStr()));
    outf("LITE elstr=%08x\n", w.lite_write_element_string(u"b", WStr(u"v&")));
    outf("LITE elstr-null=%08x\n", w.lite_write_element_string(u"c", WStr()));
    outf("LITE start2=%08x\n", w.lite_write_start_element(u"d"));
    outf("LITE end-wrong=%08x\n", w.lite_write_end_element(u"zz"));
    outf("LITE start3=%08x\n", w.lite_write_start_element(u"e"));
    outf("LITE fullend=%08x\n", w.lite_write_full_end_element(u"e"));
    outf("LITE string=%08x\n", w.write_string(WStr(u"s")));
    outf("LITE end=%08x\n", w.lite_write_end_element(u"p:a"));
    outf("LITE enddoc=%08x\n", w.write_end_document());
    outf("LITE flush=%08x\n", w.flush());
    outf("  lite n=%u ", static_cast<u32>(stream->size()));
    put_bytes(*stream);
    g_out += '\n';
    w.finish();
    outf("  lite-final n=%u ", static_cast<u32>(stream->size()));
    put_bytes(*stream);
    g_out += '\n';
}

// --------------------------------------------------------------- encodings

std::u16string widen(const char* s) {
    std::u16string w;
    while (*s) w.push_back(static_cast<unsigned char>(*s++));
    return w;
}

std::string narrow(std::u16string_view s) {
    std::string n;
    for (char16_t c : s) n.push_back(static_cast<char>(c));
    return n;
}

void encodings() {
    static const char* names[] = {"utf-8", "UTF-8", "utf8", "utf-16", "UTF-16LE", "utf-16be", "ucs-2",
        "unicode", "unicodeFFFE", "iso-10646-ucs-2", "utf-32", "iso-8859-1", "latin1", "ISO_8859-1", "l1",
        "iso-8859-2", "iso-8859-5", "iso-8859-7", "iso-8859-9", "iso-8859-15", "windows-1250",
        "windows-1251", "windows-1252", "windows-1253", "windows-1254", "windows-1255", "windows-1256",
        "windows-1257", "windows-1258", "cp1252", "us-ascii", "ascii", "ANSI_X3.4-1968", "shift_jis",
        "sjis", "euc-jp", "iso-2022-jp", "gb2312", "gbk", "gb18030", "big5", "euc-kr", "ks_c_5601-1987",
        "koi8-r", "koi8-u", "ibm437", "cp437", "ibm850", "macintosh", "x-mac-roman", "utf-7", "x-unknown", "iso-8859-3", "iso-8859-4",
        "iso-8859-6", "iso-8859-8", "iso-8859-10", "iso-8859-13", "ucs-4", "iso-10646-ucs-4", "UCS-4", "utf-32le",
        " utf-8", "utf-8 ", "Windows-1252", "ISO-8859-1"};
    const std::u16string value = u"\x00e9\x20ac\x0416";
    for (const char* name : names) {
        const std::string doc = std::string("<?xml version=\"1.0\" encoding=\"") + name + "\"?><a>\xE9\x80</a>";
        ReaderEngine r;
        r.set_input(ReaderInput{memory_source(std::vector<u8>(doc.begin(), doc.end())), 0, false, false, u""});
        u32 t = 0, h = 0;
        while ((h = r.read(&t)) == S_OK && t != XmlNodeType_Text) {}
        std::u16string_view v;
        if (h == S_OK) r.get_value(&v);
        outf("ENC read %s hr=%08x ", name, h);
        put_w(h == S_OK ? v.data() : nullptr, h == S_OK ? static_cast<u32>(v.size()) : 0);
        g_out += '\n';

        auto stream = std::make_shared<std::vector<u8>>();
        WriterOutput out;
        out.sink = [stream](const u8* d, u32 cb, u32* written) -> u32 {
            stream->insert(stream->end(), d, d + cb);
            *written = cb;
            return S_OK;
        };
        out = writer_output_for_name(out.sink, widen(name));
        WriterEngine w;
        w.set_output(out);
        const u32 h1 = w.write_start_document(0);
        const u32 h2 = w.write_element_string(WStr(), WStr(u"a"), WStr(), WStr(value));
        const u32 h3 = w.flush();
        outf("ENC write %s hr=00000000 %08x %08x %08x ", name, h1, h2, h3);
        put_bytes(*stream);
        g_out += '\n';
    }
    static const u32 cps[] = {0, 1, 2, 3, 37, 437, 850, 874, 932, 936, 949, 950, 1200, 1201, 1250, 1251, 1252, 1253,
        1254, 1255, 1256, 1257, 1258, 10000, 12000, 12001, 20127, 20866, 21866, 28591, 28592, 28595, 28605, 50220,
        51932, 54936, 65000, 65001, 28593, 28594, 28596, 28597, 28598, 28599, 28603, 1252};
    for (u32 cpv : cps) {
        auto stream = std::make_shared<std::vector<u8>>();
        WriterOutput out;
        out.sink = [stream](const u8* d, u32 cb, u32* written) -> u32 {
            stream->insert(stream->end(), d, d + cb);
            *written = cb;
            return S_OK;
        };
        out = writer_output_for_codepage(out.sink, cpv);
        WriterEngine w;
        w.set_output(out);
        const u32 h1 = w.write_start_document(0);
        const u32 h2 = w.write_element_string(WStr(), WStr(u"a"), WStr(), WStr(value));
        const u32 h3 = w.flush();
        outf("CP write %u hr=00000000 %08x %08x %08x ", cpv, h1, h2, h3);
        put_bytes(*stream);
        g_out += '\n';

        static const char kDoc[] = "<a>\xE9\x80</a>";
        ReaderEngine r;
        r.set_input(input_for_codepage(memory_source(std::vector<u8>(kDoc, kDoc + 9)), cpv, false, u""));
        u32 t = 0, hr = 0;
        while ((hr = r.read(&t)) == S_OK && t != XmlNodeType_Text) {}
        std::u16string_view v;
        if (hr == S_OK) r.get_value(&v);
        outf("CP read %u hr=00000000 %08x ", cpv, hr);
        put_w(hr == S_OK ? v.data() : nullptr, hr == S_OK ? static_cast<u32>(v.size()) : 0);
        g_out += '\n';
    }
}

// ---------------------------------------------------------------- resolver

void resolver_cases() {
    struct Case {
        const char* name;
        const char* doc;
        int resolver;
        int mode;
    };
    static const Case cases[] = {
        {"ext_noresolver", "<!DOCTYPE r [<!ENTITY e SYSTEM \"e.xml\">]><r>&e;</r>", 0, 0},
        {"ext_resolver", "<!DOCTYPE r [<!ENTITY e SYSTEM \"e.xml\">]><r>&e;</r>", 1, 0},
        {"ext_textdecl", "<!DOCTYPE r [<!ENTITY e SYSTEM \"t.xml\">]><r>&e;</r>", 1, 0},
        {"ext_public", "<!DOCTYPE r [<!ENTITY e PUBLIC \"-//E\" \"e.xml\">]><r>&e;</r>", 1, 0},
        {"ext_fail", "<!DOCTYPE r [<!ENTITY e SYSTEM \"e.xml\">]><r>&e;</r>", 1, 1},
        {"ext_null", "<!DOCTYPE r [<!ENTITY e SYSTEM \"e.xml\">]><r>&e;</r>", 1, 2},
        {"ext_in_attr", "<!DOCTYPE r [<!ENTITY e SYSTEM \"e.xml\">]><r a=\"&e;\"/>", 1, 0},
        {"ext_dtd", "<!DOCTYPE r SYSTEM \"r.dtd\"><r a=\"1\">&d;</r>", 1, 0},
        {"ext_dtd_noresolver", "<!DOCTYPE r SYSTEM \"r.dtd\"><r a=\"1\"/>", 0, 0},
        {"ndata", "<!DOCTYPE r [<!NOTATION n SYSTEM \"n\"><!ENTITY u SYSTEM \"u.bin\" NDATA n>]><r>&u;</r>", 1, 0},
        {"pe_between", "<!DOCTYPE r [<!ENTITY % p \"<!ENTITY e 'pe'>\"> %p; ]><r>&e;</r>", 1, 0},
        {"pe_inside", "<!DOCTYPE r [<!ENTITY % p \"'x'\"><!ENTITY e %p;>]><r>&e;</r>", 1, 0},
        {"pe_external", "<!DOCTYPE r [<!ENTITY % p SYSTEM \"p.dtd\"> %p; ]><r/>", 1, 0},
        {"ent_lt_attr", "<!DOCTYPE r [<!ENTITY e \"a<b\">]><r a=\"&e;\"/>", 0, 0},
        {"ent_predef_redecl", "<!DOCTYPE r [<!ENTITY lt \"&#38;#60;\"><!ENTITY amp \"&#38;#38;\">]><r>&lt;&amp;</r>", 0, 0},
        {"ent_charref_in_value", "<!DOCTYPE r [<!ENTITY e \"&#60;i/&#62;\">]><r>&e;</r>", 0, 0},
        {"attlist_types", "<!DOCTYPE r [<!ATTLIST r t NMTOKENS \"  a   b  \" i ID #IMPLIED f CDATA #FIXED \"fx\" e (x|y) \"y\">]><r t=\"  c  d \" i=\" id1 \"/>", 0, 0},
        {"attlist_xmlns_default", "<!DOCTYPE r [<!ATTLIST r xmlns CDATA \"urn:d\" xmlns:p CDATA \"urn:p\" p:z CDATA \"9\">]><r/>", 0, 0},
        {"dtd_comment_pi", "<!DOCTYPE r [<!-- c --><?pi x?><!ELEMENT r (#PCDATA)>]><r/>", 0, 0},
        {"dtd_bad_decl", "<!DOCTYPE r [<!ELEMENTX r ANY>]><r/>", 0, 0},
        {"dtd_bad_entity", "<!DOCTYPE r [<!ENTITY e>]><r/>", 0, 0},
        {"dtd_bad_attlist", "<!DOCTYPE r [<!ATTLIST r a BOGUS #IMPLIED>]><r/>", 0, 0},
        {"dtd_bad_notation", "<!DOCTYPE r [<!NOTATION n>]><r/>", 0, 0},
        {"dtd_unclosed", "<!DOCTYPE r [<!ENTITY e \"v\">", 0, 0},
        {"dtd_after_root", "<r/><!DOCTYPE r>", 0, 0},
        {"dtd_twice", "<!DOCTYPE r><!DOCTYPE r><r/>", 0, 0},
        {"dtd_ws", "<!DOCTYPE   r   [ ]  ><r/>", 0, 0},
        {"dtd_condsect", "<!DOCTYPE r [<![INCLUDE[<!ENTITY e \"v\">]]>]><r/>", 0, 0},
    };
    for (const Case& c : cases) {
        ReaderEngine r;
        outf("RCASE %s\n", c.name);
        r.set_property(XmlReaderProperty_DtdProcessing, 1);
        const int mode = c.mode;
        if (c.resolver) {
            r.set_resolver([mode](std::u16string_view base, std::u16string_view pub, std::u16string_view sys,
                                  std::optional<ReaderInput>* out) -> u32 {
                outf("  resolve base=");
                put_w(base.data() ? base.data() : u"", static_cast<u32>(base.size()));
                outf(" pub=");
                put_w(pub.data() ? pub.data() : u"", static_cast<u32>(pub.size()));
                outf(" sys=");
                put_w(sys.data() ? sys.data() : u"", static_cast<u32>(sys.size()));
                outf(" mode=%d\n", mode);
                if (mode == 1) return E_FAIL;
                if (mode == 2) return S_OK;
                std::string text = "zz";
                if (sys == u"e.xml") text = "<x>ext</x>";
                else if (sys == u"t.xml") text = "<?xml version=\"1.0\" encoding=\"utf-8\"?>tdecl";
                else if (sys == u"r.dtd") text = "<!ENTITY d \"dd\"><!ATTLIST r b CDATA \"bdef\">";
                ReaderInput in;
                in.source = memory_source(std::vector<u8>(text.begin(), text.end()));
                *out = std::move(in);
                return S_OK;
            });
            outf(" setresolver=00000000 refs=?\n");
        }
        outf(" getresolver same=1\n");
        const std::string doc = c.doc;
        ReaderInput in;
        in.source = memory_source(std::vector<u8>(doc.begin(), doc.end()));
        r.set_input(std::move(in));
        for (int g = 0; g < 40; ++g) {
            u32 t = 0;
            const u32 h = r.read(&t);
            if (h != S_OK) {
                u32 line = 0, pos = 0;
                r.line_number(&line);
                r.line_position(&pos);
                outf(" END hr=%08x line=%u pos=%u\n", h, line, pos);
                break;
            }
            dump_node(r, " N");
            u32 ha = r.move_to_first_attribute();
            while (ha == S_OK) {
                dump_node(r, "  A");
                ha = r.move_to_next_attribute();
            }
            r.move_to_element();
        }
        outf(" release=? resolver-refs=?\n");
    }
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return out;
}

/// COM-layer lines (reference counts, QueryInterface, release) are not
/// produced by the engines.
bool engine_line(const std::string& l) {
    return l.find("refs") == std::string::npos && l.find("release=") == std::string::npos &&
           l.rfind("  qi ", 0) != 0;
}

std::vector<std::string> section(const std::vector<std::string>& all, const char* first_prefix) {
    std::vector<std::string> out;
    bool on = false;
    for (const auto& l : all) {
        if (!on && l.rfind(first_prefix, 0) == 0) on = true;
        if (on && engine_line(l)) out.push_back(l);
    }
    return out;
}

std::vector<std::string> expected_lines() {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/xmllite/")) + "/oracle_data/xmllite_probe64.expected";
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return lines_of(ss.str());
}

/// Compare two sections; the DTD default attributes of
/// attlist_xmlns_default are compared as a set (x86 and x64 differ).
void compare(const std::vector<std::string>& want, const std::vector<std::string>& got_all, const char* what) {
    std::vector<std::string> got;
    for (const auto& l : got_all)
        if (engine_line(l)) got.push_back(l);
    if (const char* dir = std::getenv("XMLLITE_DUMP_DIR")) {
        std::ofstream w(std::string(dir) + "/" + what + ".want"), g(std::string(dir) + "/" + what + ".got");
        for (const auto& l : want) w << l << "\n";
        for (const auto& l : got) g << l << "\n";
    }
    usize mismatches = 0;
    const usize n = std::max(want.size(), got.size());
    for (usize i = 0; i < n && mismatches < 25; ++i) {
        const std::string w = i < want.size() ? want[i] : "<missing>";
        const std::string g = i < got.size() ? got[i] : "<missing>";
        if (w != g) {
            ++mismatches;
            ADD_FAILURE() << what << " line " << i << "\n  want: " << w << "\n  got:  " << g;
        }
    }
    EXPECT_EQ(want.size(), got.size()) << what;
}

std::vector<std::string> take(const std::vector<std::string>& lines, const char* from, const char* until) {
    std::vector<std::string> out;
    bool on = false;
    for (const auto& l : lines) {
        if (!on && l.rfind(from, 0) == 0) on = true;
        else if (on && until && l.rfind(until, 0) == 0) break;
        if (on) out.push_back(l);
    }
    return out;
}

void sort_default_block(std::vector<std::string>* lines) {
    for (usize i = 0; i < lines->size(); ++i) {
        if ((*lines)[i] != "RCASE attlist_xmlns_default") continue;
        usize b = i + 1;
        while (b < lines->size() && (*lines)[b].rfind("  A ", 0) != 0) ++b;
        usize e = b;
        while (e < lines->size() && (*lines)[e].rfind("  A ", 0) == 0) ++e;
        std::sort(lines->begin() + static_cast<long>(b), lines->begin() + static_cast<long>(e));
    }
}

} // namespace

TEST(XmlLiteOracle, ReaderCasesMatchWindows) {
    g_out.clear();
    for (const auto& c : xl_reader_cases) run_reader_case(c);
    const auto all = expected_lines();
    ASSERT_FALSE(all.empty());
    const auto want = take(section(all, "CASE "), "CASE ", "WAPI ");
    compare(want, lines_of(g_out), "reader");
}

TEST(XmlLiteOracle, WriterScenariosMatchWindows) {
    g_out.clear();
    run_writer();
    const auto all = expected_lines();
    const auto want = take(section(all, "SCENARIO "), "SCENARIO ", "LITE ");
    compare(want, lines_of(g_out), "writer");
}

TEST(XmlLiteOracle, LiteWriterMatchesWindows) {
    g_out.clear();
    writer_lite();
    const auto all = expected_lines();
    const auto want = take(section(all, "LITE "), "LITE ", "ENC ");
    compare(want, lines_of(g_out), "lite");
}

TEST(XmlLiteOracle, EncodingsMatchWindows) {
    g_out.clear();
    encodings();
    const auto all = expected_lines();
    const auto want = take(section(all, "ENC "), "ENC ", "RCASE ");
    compare(want, lines_of(g_out), "encodings");
}

TEST(XmlLiteOracle, DtdAndResolverMatchWindows) {
    g_out.clear();
    resolver_cases();
    const auto all = expected_lines();
    auto want = take(section(all, "RCASE "), "RCASE ", nullptr);
    auto got = lines_of(g_out);
    std::vector<std::string> got_f;
    for (const auto& l : got)
        if (engine_line(l)) got_f.push_back(l);
    sort_default_block(&want);
    sort_default_block(&got_f);
    compare(want, got_f, "resolver");
}

TEST(XmlLiteOracle, RecordingsAgreeAcrossBitness) {
    // The x86 recording equals the x64 one except for the pointer-size line
    // and the unordered DTD default attributes.
    std::string base = __FILE__;
    base = base.substr(0, base.rfind("/winapi/xmllite/")) + "/oracle_data/";
    auto read = [&](const char* name) {
        std::ifstream f(base + name);
        std::stringstream ss;
        ss << f.rdbuf();
        return lines_of(ss.str());
    };
    auto a = read("xmllite_probe32.expected");
    auto b = read("xmllite_probe64.expected");
    ASSERT_EQ(a.size(), b.size());
    sort_default_block(&a);
    sort_default_block(&b);
    for (usize i = 1; i < a.size(); ++i) EXPECT_EQ(a[i], b[i]) << "line " << i;
}
