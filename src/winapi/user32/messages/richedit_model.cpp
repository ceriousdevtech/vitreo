// SPDX-License-Identifier: LGPL-2.1-only

/// @file richedit_model.cpp
/// @brief The Rich Edit document: storage, formats, RTF in and out, links,
///        search and word breaks. See richedit_model.hpp for the contract.

#include "winapi/user32/messages/richedit_model.hpp"
#include "winapi/user32/messages/sdk_richedit.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <string>

namespace vitreo::winapi::inline user32 {
namespace richedit {

namespace re = sdk_richedit;

namespace {
constexpr char16_t kCR = u'\r';
constexpr char16_t kVT = 0x000B;
/// CFM bits whose CFE bit has the same value.
constexpr u32 kEffectBits = re::CFE_BOLD | re::CFE_ITALIC | re::CFE_UNDERLINE | re::CFE_STRIKEOUT |
                            re::CFE_PROTECTED | re::CFE_LINK | re::CFE_SMALLCAPS | re::CFE_ALLCAPS |
                            re::CFE_HIDDEN | re::CFE_OUTLINE | re::CFE_SHADOW | re::CFE_EMBOSS | re::CFE_IMPRINT |
                            re::CFE_DISABLED | re::CFE_REVISED | re::CFE_SUBSCRIPT | re::CFE_SUPERSCRIPT;
} // namespace

CharFormat default_char_format() {
    CharFormat cf;
    cf.effects = re::CFE_AUTOCOLOR | re::CFE_AUTOBACKCOLOR;
    return cf;
}

ParaFormat default_para_format() { return ParaFormat{}; }

void apply_char_format(CharFormat& d, const CharFormat& s, u32 mask) {
    const u32 eff = mask & kEffectBits;
    d.effects = (d.effects & ~eff) | (s.effects & eff);
    if (mask & re::CFM_COLOR) {
        d.effects = (d.effects & ~re::CFE_AUTOCOLOR) | (s.effects & re::CFE_AUTOCOLOR);
        d.color = s.color;
    }
    if (mask & re::CFM_BACKCOLOR) {
        d.effects = (d.effects & ~re::CFE_AUTOBACKCOLOR) | (s.effects & re::CFE_AUTOBACKCOLOR);
        d.back = s.back;
    }
    if (mask & re::CFM_SIZE) d.height = std::clamp(s.height, 0, 1638 * 20);  // yHeightCharPtsMost
    if (mask & re::CFM_OFFSET) d.offset = s.offset;
    if (mask & re::CFM_CHARSET) d.charset = s.charset;
    if (mask & re::CFM_FACE) {
        d.face = s.face;
        d.pitch = s.pitch;
    }
    if (mask & re::CFM_WEIGHT) {
        d.weight = s.weight;
        // The weight decides boldness (FW_SEMIBOLD and heavier draw bold).
        if (s.weight >= 600) d.effects |= re::CFE_BOLD;
        else d.effects &= ~re::CFE_BOLD;
    } else if (mask & re::CFM_BOLD) {
        d.weight = (s.effects & re::CFE_BOLD) ? 700 : 400;
    }
    if (mask & re::CFM_SPACING) d.spacing = s.spacing;
    if (mask & re::CFM_LCID) d.lcid = s.lcid;
    if (mask & re::CFM_COOKIE) d.cookie = s.cookie;
    if (mask & re::CFM_STYLE) d.style = s.style;
    if (mask & re::CFM_KERNING) d.kerning = s.kerning;
    if (mask & re::CFM_UNDERLINETYPE) {
        d.underline_type = s.underline_type;
        d.underline_color = s.underline_color;
        if (s.underline_type == re::CFU_UNDERLINENONE) d.effects &= ~re::CFE_UNDERLINE;
        else if (!(mask & re::CFM_UNDERLINE)) d.effects |= re::CFE_UNDERLINE;
    }
    if (mask & re::CFM_ANIMATION) d.animation = s.animation;
    if (mask & re::CFM_REVAUTHOR) d.rev_author = s.rev_author;
}

u32 char_format_agreement(const CharFormat& a, const CharFormat& b) {
    u32 m = 0;
    for (u32 bit = 1; bit != 0; bit <<= 1) {
        if (!(kEffectBits & bit)) continue;
        if ((a.effects & bit) == (b.effects & bit)) m |= bit;
    }
    // CFM_SUBSCRIPT and CFM_SUPERSCRIPT are one two-bit field.
    if ((a.effects & re::CFM_SUBSCRIPT) != (b.effects & re::CFM_SUBSCRIPT)) m &= ~re::CFM_SUBSCRIPT;
    if ((a.effects & re::CFE_AUTOCOLOR) == (b.effects & re::CFE_AUTOCOLOR) &&
        ((a.effects & re::CFE_AUTOCOLOR) || a.color == b.color))
        m |= re::CFM_COLOR;
    if ((a.effects & re::CFE_AUTOBACKCOLOR) == (b.effects & re::CFE_AUTOBACKCOLOR) &&
        ((a.effects & re::CFE_AUTOBACKCOLOR) || a.back == b.back))
        m |= re::CFM_BACKCOLOR;
    if (a.height == b.height) m |= re::CFM_SIZE;
    if (a.offset == b.offset) m |= re::CFM_OFFSET;
    if (a.charset == b.charset) m |= re::CFM_CHARSET;
    if (a.face == b.face) m |= re::CFM_FACE;
    if (a.weight == b.weight) m |= re::CFM_WEIGHT;
    if (a.spacing == b.spacing) m |= re::CFM_SPACING;
    if (a.lcid == b.lcid) m |= re::CFM_LCID;
    if (a.cookie == b.cookie) m |= re::CFM_COOKIE;
    if (a.style == b.style) m |= re::CFM_STYLE;
    if (a.kerning == b.kerning) m |= re::CFM_KERNING;
    if (a.underline_type == b.underline_type) m |= re::CFM_UNDERLINETYPE;
    if (a.animation == b.animation) m |= re::CFM_ANIMATION;
    if (a.rev_author == b.rev_author) m |= re::CFM_REVAUTHOR;
    // CFM_EXTENDED / CFM_MATH* (0x02000000 is CFM_LCID; 0x08000000 CFM_CHARSET
    // and 0x10000000 CFM_OFFSET share their bits) need no separate test.
    return m;
}

void apply_para_format(ParaFormat& d, const ParaFormat& s, u32 mask) {
    if (mask & re::PFM_STARTINDENT) d.start_indent = s.start_indent;
    else if (mask & re::PFM_OFFSETINDENT) d.start_indent += s.start_indent;
    if (mask & re::PFM_RIGHTINDENT) d.right_indent = s.right_indent;
    if (mask & re::PFM_OFFSET) d.offset = s.offset;
    if (mask & re::PFM_ALIGNMENT) d.alignment = s.alignment;
    if (mask & re::PFM_TABSTOPS) d.tabs = s.tabs;
    if (mask & re::PFM_NUMBERING) d.numbering = s.numbering;
    if (mask & re::PFM_SPACEBEFORE) d.space_before = s.space_before;
    if (mask & re::PFM_SPACEAFTER) d.space_after = s.space_after;
    if (mask & re::PFM_LINESPACING) {
        d.line_spacing = s.line_spacing;
        d.line_spacing_rule = s.line_spacing_rule;
    }
    if (mask & re::PFM_STYLE) d.style = s.style;
    if (mask & re::PFM_OUTLINELEVEL) d.outline_level = s.outline_level;
    if (mask & re::PFM_SHADING) {
        d.shading_weight = s.shading_weight;
        d.shading_style = s.shading_style;
    }
    if (mask & re::PFM_NUMBERINGSTART) d.numbering_start = s.numbering_start;
    if (mask & re::PFM_NUMBERINGSTYLE) d.numbering_style = s.numbering_style;
    if (mask & re::PFM_NUMBERINGTAB) d.numbering_tab = s.numbering_tab;
    if (mask & re::PFM_BORDER) {
        d.border_space = s.border_space;
        d.border_width = s.border_width;
        d.borders = s.borders;
    }
    // PFM_RTLPARA .. PFM_TABLE: each effect bit is its mask bit >> 16.
    const u32 effects = (mask & re::PFM_EFFECTS) >> 16;
    d.effects = static_cast<u16>((d.effects & ~effects) | (s.effects & effects));
}

u32 para_format_agreement(const ParaFormat& a, const ParaFormat& b) {
    u32 m = 0;
    if (a.start_indent == b.start_indent) m |= re::PFM_STARTINDENT;
    if (a.right_indent == b.right_indent) m |= re::PFM_RIGHTINDENT;
    if (a.offset == b.offset) m |= re::PFM_OFFSET;
    if (a.alignment == b.alignment) m |= re::PFM_ALIGNMENT;
    if (a.tabs == b.tabs) m |= re::PFM_TABSTOPS;
    if (a.numbering == b.numbering) m |= re::PFM_NUMBERING;
    if (a.space_before == b.space_before) m |= re::PFM_SPACEBEFORE;
    if (a.space_after == b.space_after) m |= re::PFM_SPACEAFTER;
    if (a.line_spacing == b.line_spacing && a.line_spacing_rule == b.line_spacing_rule) m |= re::PFM_LINESPACING;
    if (a.style == b.style) m |= re::PFM_STYLE;
    if (a.outline_level == b.outline_level) m |= re::PFM_OUTLINELEVEL;
    if (a.shading_weight == b.shading_weight && a.shading_style == b.shading_style) m |= re::PFM_SHADING;
    if (a.numbering_start == b.numbering_start) m |= re::PFM_NUMBERINGSTART;
    if (a.numbering_style == b.numbering_style) m |= re::PFM_NUMBERINGSTYLE;
    if (a.numbering_tab == b.numbering_tab) m |= re::PFM_NUMBERINGTAB;
    if (a.border_space == b.border_space && a.border_width == b.border_width && a.borders == b.borders)
        m |= re::PFM_BORDER;
    for (u32 bit = 0x10000; bit != 0 && bit <= 0x80000000u; bit <<= 1) {
        if (!(re::PFM_EFFECTS & bit)) continue;
        const u32 e = bit >> 16;
        if ((a.effects & e) == (b.effects & e)) m |= bit;
    }
    return m & re::PFM_ALL2;
}

Fragment plain_fragment(std::u16string_view text, const CharFormat& cf, const ParaFormat& pf, bool fold) {
    Fragment f;
    f.text.reserve(text.size());
    for (usize i = 0; i < text.size(); ++i) {
        const char16_t c = text[i];
        if (fold && c == u'\r') {
            if (i + 1 < text.size() && text[i + 1] == u'\n') ++i;
            f.text.push_back(kCR);
        } else if (fold && c == u'\n') {
            f.text.push_back(kCR);
        } else {
            f.text.push_back(c);
        }
    }
    f.cf.assign(f.text.size(), cf);
    for (char16_t c : f.text)
        if (c == kCR) f.paras.push_back(pf);
    return f;
}

// =============================================================================
// Document
// =============================================================================

Document::Document() { clear(default_char_format(), default_para_format()); }

u32 Document::intern(const CharFormat& cf) {
    for (u32 i = 0; i < m_cf_table.size(); ++i)
        if (m_cf_table[i] == cf) return i;
    m_cf_table.push_back(cf);
    return static_cast<u32>(m_cf_table.size() - 1);
}

u32 Document::intern(const ParaFormat& pf) {
    for (u32 i = 0; i < m_pf_table.size(); ++i)
        if (m_pf_table[i] == pf) return i;
    m_pf_table.push_back(pf);
    return static_cast<u32>(m_pf_table.size() - 1);
}

void Document::compact() {
    // Merge formats a mapping made equal, and drop unused ones.
    std::vector<CharFormat> table;
    std::vector<u32> remap(m_cf_table.size(), 0);
    std::vector<bool> used(m_cf_table.size(), false);
    for (u32 i : m_cf) used[i] = true;
    for (u32 i = 0; i < m_cf_table.size(); ++i) {
        if (!used[i]) continue;
        u32 j = 0;
        for (; j < table.size(); ++j)
            if (table[j] == m_cf_table[i]) break;
        if (j == table.size()) table.push_back(m_cf_table[i]);
        remap[i] = j;
    }
    for (auto& i : m_cf) i = remap[i];
    m_cf_table = std::move(table);
}

void Document::clear(const CharFormat& cf, const ParaFormat& pf) {
    m_cf_table.clear();
    m_pf_table.clear();
    m_text = u"\r";
    m_cf.assign(1, intern(cf));
    m_pf.assign(1, intern(pf));
}

const ParaFormat& Document::para_format(i32 cp) const {
    return m_pf_table[m_pf[static_cast<usize>(paragraph_end(cp))]];
}

bool Document::is_para_end(i32 cp) const {
    const char16_t c = m_text[static_cast<usize>(cp)];
    if (!m_v1) return c == kCR;
    if (c == u'\n') return true;
    if (c != kCR) return false;
    return cp + 1 >= static_cast<i32>(m_text.size()) || m_text[static_cast<usize>(cp + 1)] != u'\n' ||
           cp == length();
}

i32 Document::paragraph_start(i32 cp) const {
    cp = std::clamp(cp, 0, length());
    while (cp > 0 && !is_para_end(cp - 1)) --cp;
    return cp;
}

i32 Document::paragraph_end(i32 cp) const {
    cp = std::clamp(cp, 0, length());
    while (!is_para_end(cp)) ++cp;
    return cp;
}

i32 Document::replace(i32 a, i32 b, const Fragment& f, bool whole) {
    a = std::clamp(a, 0, length());
    b = std::clamp(b, a, length());
    // The paragraph marks removed take their formats with them; the
    // paragraph the removal merges into keeps the mark that ends it.
    std::vector<u32> cf_ids;
    cf_ids.reserve(f.text.size());
    for (usize i = 0; i < f.text.size(); ++i) cf_ids.push_back(intern(i < f.cf.size() ? f.cf[i] : f.cf.back()));
    std::vector<u32> pf_ids(f.text.size(), 0);
    usize para = 0;
    for (usize i = 0; i < f.text.size(); ++i) {
        if (f.text[i] == kCR) {
            pf_ids[i] = intern(para < f.paras.size() ? f.paras[para] : default_para_format());
            ++para;
        } else if (m_v1 && f.text[i] == u'\n') {
            // 1.0 storage: the LF of a CRLF shares the CR's paragraph; a lone
            // LF ends one of its own.
            if (i > 0 && f.text[i - 1] == kCR) pf_ids[i] = pf_ids[i - 1];
            else {
                pf_ids[i] = intern(para < f.paras.size() ? f.paras[para] : default_para_format());
                ++para;
            }
        }
    }
    m_text.replace(static_cast<usize>(a), static_cast<usize>(b - a), f.text);
    m_cf.erase(m_cf.begin() + a, m_cf.begin() + b);
    m_cf.insert(m_cf.begin() + a, cf_ids.begin(), cf_ids.end());
    m_pf.erase(m_pf.begin() + a, m_pf.begin() + b);
    m_pf.insert(m_pf.begin() + a, pf_ids.begin(), pf_ids.end());
    const i32 end = a + static_cast<i32>(f.text.size());
    if (whole) {
        const usize last = m_text.size() - 1;
        if (f.tail) m_pf[last] = intern(*f.tail);
        if (!f.cf.empty()) m_cf[last] = intern(f.cf.back());
    }
    compact();
    return end;
}

Fragment Document::slice(i32 a, i32 b) const {
    a = std::clamp(a, 0, length() + 1);
    b = std::clamp(b, a, length() + 1);
    Fragment f;
    f.text = m_text.substr(static_cast<usize>(a), static_cast<usize>(b - a));
    for (i32 i = a; i < b; ++i) {
        f.cf.push_back(m_cf_table[m_cf[static_cast<usize>(i)]]);
        if (m_text[static_cast<usize>(i)] == kCR) f.paras.push_back(m_pf_table[m_pf[static_cast<usize>(i)]]);
    }
    if (b <= length()) f.tail = para_format(b);
    return f;
}

void Document::set_char_format(i32 a, i32 b, const CharFormat& src, u32 mask) {
    a = std::clamp(a, 0, length() + 1);
    b = std::clamp(b, a, length() + 1);
    std::map<u32, u32> done;
    for (i32 i = a; i < b; ++i) {
        u32& id = m_cf[static_cast<usize>(i)];
        auto it = done.find(id);
        if (it == done.end()) {
            CharFormat c = m_cf_table[id];
            apply_char_format(c, src, mask);
            it = done.emplace(id, intern(c)).first;
        }
        id = it->second;
    }
    compact();
}

void Document::set_char_effect(i32 a, i32 b, u32 effect, bool on) {
    a = std::clamp(a, 0, length() + 1);
    b = std::clamp(b, a, length() + 1);
    std::map<u32, u32> done;
    for (i32 i = a; i < b; ++i) {
        u32& id = m_cf[static_cast<usize>(i)];
        auto it = done.find(id);
        if (it == done.end()) {
            CharFormat c = m_cf_table[id];
            c.effects = on ? (c.effects | effect) : (c.effects & ~effect);
            it = done.emplace(id, intern(c)).first;
        }
        id = it->second;
    }
    compact();
}

void Document::set_para_format(i32 a, i32 b, const ParaFormat& src, u32 mask) {
    i32 p = paragraph_end(a);
    const i32 last = paragraph_end(std::max(a, b > a ? b - 1 : a));
    for (;;) {
        ParaFormat f = m_pf_table[m_pf[static_cast<usize>(p)]];
        apply_para_format(f, src, mask);
        m_pf[static_cast<usize>(p)] = intern(f);
        if (p >= last || p >= length()) break;
        p = paragraph_end(p + 1);
    }
}

void Document::set_final_format(const CharFormat& cf) { m_cf.back() = intern(cf); compact(); }

// =============================================================================
// RTF reader
// =============================================================================

bool looks_like_rtf(std::string_view s) { return s.size() >= 5 && s.compare(0, 5, "{\\rtf") == 0; }

namespace {

/// Windows charset -> code page (Learn "TranslateCharsetInfo" charsets).
u32 charset_code_page(u32 charset, u32 doc_cp) {
    switch (charset) {
    case 0: case 1: return doc_cp;
    case 2: return codepage::kCpSymbol;
    case 77: return 10000;
    case 128: return 932;
    case 129: return 949;
    case 130: return 1361;
    case 134: return 936;
    case 136: return 950;
    case 161: return 1253;
    case 162: return 1254;
    case 163: return 1258;
    case 177: return 1255;
    case 178: return 1256;
    case 186: return 1257;
    case 204: return 1251;
    case 222: return 874;
    case 238: return 1250;
    case 255: return 437;
    default: return doc_cp;
    }
}

struct FontEntry {
    std::u16string face;
    u8 charset = 1;   ///< DEFAULT_CHARSET when \fcharset is absent (measured)
    u8 pitch = 0;
};

enum class Dest { Text, FontTable, ColorTable, Skip, FieldInst, PnText, PnTextBefore, PnTextAfter, Pn };

struct State {
    CharFormat cf;
    ParaFormat pf;
    i32 uc = 1;
    Dest dest = Dest::Text;
    i32 font = -1;
    bool link_result = false;   ///< inside a HYPERLINK field's result
    bool in_table = false;
};

class RtfReader {
public:
    RtfReader(std::string_view in, const CharFormat& plain, const ParaFormat& base_pf, u32 cp, bool whole,
              Fragment& out, bool crlf)
        : m_in(in), m_plain(plain), m_base_pf(base_pf), m_doc_cp(cp), m_whole(whole), m_crlf(crlf), m_out(out) {}

    RtfReadResult run() {
        RtfReadResult r;
        if (!looks_like_rtf(m_in)) {
            r.error = -16;
            return r;
        }
        State st;
        st.cf = m_plain;
        st.pf = m_base_pf;
        m_stack.push_back(st);
        while (m_pos < m_in.size()) {
            const char c = m_in[m_pos];
            if (c == '{') {
                flush_bytes();
                ++m_pos;
                m_stack.push_back(m_stack.back());
                ++m_depth_opened;
                continue;
            }
            if (c == '}') {
                flush_bytes();
                ++m_pos;
                end_group();
                if (m_stack.empty()) break;
                continue;
            }
            if (c == '\\') {
                control();
                continue;
            }
            if (c == '\r' || c == '\n') { ++m_pos; continue; }
            ++m_pos;
            if (c == '\t') { flush_bytes(); emit_char(u'\t'); continue; }
            text_byte(static_cast<u8>(c));
        }
        flush_bytes();
        // A full-document stream: the last \par merges with the final mark
        // (measured: 3 \par + a final \par give four paragraphs and no
        // trailing CR).
        if (m_whole && !m_out.text.empty() && (m_out.text.back() == kCR || m_out.text.back() == u'\n') &&
            m_last_was_par) {
            m_out.tail = m_out.paras.back();
            if (m_crlf && m_out.text.back() == u'\n') {
                m_out.text.pop_back();
                m_out.cf.pop_back();
            }
            m_out.text.pop_back();
            m_out.cf.pop_back();
            m_out.paras.pop_back();
        } else if (!m_stack.empty()) {
            m_out.tail = m_stack.back().pf;
        } else {
            m_out.tail = m_last_pf;
        }
        r.ok = true;
        r.unsupported = std::move(m_unsupported);
        return r;
    }

private:
    State& st() { return m_stack.back(); }

    void note(const char* what) {
        for (const auto& u : m_unsupported)
            if (u == what) return;
        m_unsupported.emplace_back(what);
    }

    void end_group() {
        State closing = m_stack.back();
        m_stack.pop_back();
        if (closing.dest == Dest::FontTable && m_font_index >= 0) {
            // A font entry group "{\f1 ...;}" closes here.
        }
        if (closing.dest == Dest::FieldInst && !m_stack.empty() && m_stack.back().dest != Dest::FieldInst) {
            m_field_inst_done = true;
        }
        if (m_field_depth > 0 && static_cast<i32>(m_stack.size()) < m_field_depth) {
            m_field_depth = 0;
            m_field_inst.clear();
            m_field_inst_done = false;
        }
        if (!m_stack.empty()) m_last_pf = m_stack.back().pf;
    }

    void text_byte(u8 b) {
        if (m_skip > 0) { --m_skip; return; }
        m_bytes.push_back(b);
    }

    u32 current_cp() {
        const State& s = st();
        if (s.font >= 0) {
            auto it = m_fonts.find(s.font);
            if (it != m_fonts.end()) return charset_code_page(it->second.charset, m_doc_cp);
        }
        return m_doc_cp;
    }

    void flush_bytes() {
        if (m_bytes.empty()) return;
        std::u16string chars;
        const u32 cp = current_cp();
        if (cp == codepage::kCpSymbol) {
            // A symbol font's bytes are its private-use code points.
            for (u8 b : m_bytes) chars.push_back(b < 0x80 ? static_cast<char16_t>(b) : static_cast<char16_t>(0xF000 + b));
        } else {
            std::vector<u16> buf(m_bytes.size() * 2 + 4, 0);
            const auto r = codepage::multi_byte_to_wide(cp, 0, m_bytes.data(), m_bytes.size(), buf.data(), buf.size());
            if (r.count == 0 && !m_bytes.empty()) {
                note("RTF text in a code page Vitreo does not convert (DBCS)");
                for (u8 b : m_bytes) chars.push_back(b < 0x80 ? static_cast<char16_t>(b) : u'�');
            } else {
                for (u32 i = 0; i < r.count; ++i) chars.push_back(static_cast<char16_t>(buf[i]));
            }
        }
        m_bytes.clear();
        for (char16_t c : chars) emit_char(c);
    }

    void emit_char(char16_t c) {
        State& s = st();
        switch (s.dest) {
        case Dest::Skip: case Dest::Pn: case Dest::PnText: return;
        case Dest::FontTable: {
            if (c == u';') {
                if (m_font_index >= 0) {
                    auto& f = m_fonts[m_font_index];
                    while (!f.face.empty() && f.face.back() == u' ') f.face.pop_back();
                }
                return;
            }
            if (m_font_index >= 0) {
                auto& f = m_fonts[m_font_index];
                if (!(f.face.empty() && c == u' ')) f.face.push_back(c);
            }
            return;
        }
        case Dest::ColorTable:
            if (c == u';') {
                m_colors.push_back(m_color_set ? std::optional<u32>(m_color) : std::nullopt);
                m_color = 0;
                m_color_set = false;
            }
            return;
        case Dest::FieldInst:
            m_field_inst.push_back(c);
            return;
        case Dest::PnTextBefore:
            m_pn_before.push_back(c);
            return;
        case Dest::PnTextAfter:
            m_pn_after.push_back(c);
            return;
        case Dest::Text:
            break;
        }
        CharFormat cf = s.cf;
        if (s.link_result) cf.effects |= re::CFE_LINK | re::CFE_LINKPROTECTED;
        m_out.text.push_back(c);
        m_out.cf.push_back(cf);
        m_last_was_par = false;
        if (c == kCR) {
            m_out.paras.push_back(s.pf);
            m_last_was_par = true;
        }
    }

    void begin_field_result() {
        // A HYPERLINK field keeps its instruction as hidden link text ahead
        // of the result (measured storage).
        std::u16string inst = m_field_inst;
        while (!inst.empty() && (inst.front() == u' ' || inst.front() == u'\t')) inst.erase(inst.begin());
        while (!inst.empty() && (inst.back() == u' ' || inst.back() == u'\t')) inst.pop_back();
        static const std::u16string kHyper = u"HYPERLINK";
        if (inst.size() >= kHyper.size() && inst.compare(0, kHyper.size(), kHyper) == 0) {
            State& s = st();
            s.dest = Dest::Text;
            CharFormat cf = s.cf;
            cf.effects |= re::CFE_HIDDEN | re::CFE_LINK | re::CFE_LINKPROTECTED;
            for (char16_t c : inst) {
                m_out.text.push_back(c);
                m_out.cf.push_back(cf);
            }
            s.link_result = true;
        }
    }

    void set_color_component(int shift, i32 v) {
        m_color = (m_color & ~(0xFFu << shift)) | (static_cast<u32>(std::clamp(v, 0, 255)) << shift);
        m_color_set = true;
    }

    std::optional<u32> color_at(i32 index) const {
        if (index < 0 || index >= static_cast<i32>(m_colors.size())) return std::nullopt;
        return m_colors[static_cast<usize>(index)];
    }

    void apply_font(i32 index) {
        State& s = st();
        s.font = index;
        auto it = m_fonts.find(index);
        if (it == m_fonts.end()) return;
        s.cf.face = it->second.face;
        s.cf.charset = it->second.charset;
        s.cf.pitch = it->second.pitch;
    }

    void set_effect(u32 bit, bool on) {
        State& s = st();
        s.cf.effects = on ? (s.cf.effects | bit) : (s.cf.effects & ~bit);
    }

    void set_underline(u8 type) {
        State& s = st();
        if (type == re::CFU_UNDERLINENONE) {
            s.cf.effects &= ~re::CFE_UNDERLINE;
        } else {
            s.cf.effects |= re::CFE_UNDERLINE;
            s.cf.underline_type = type;
        }
    }

    void add_tab(i32 pos) {
        State& s = st();
        if (s.pf.tabs.size() >= 32) return;   // MAX_TAB_STOPS
        const i32 v = static_cast<i32>((static_cast<u32>(pos) & 0x00FFFFFFu) | (m_tab_align << 24) | (m_tab_leader << 28));
        s.pf.tabs.push_back(v);
        m_tab_align = 0;
        m_tab_leader = 0;
    }

    void par() {
        emit_char(kCR);
        if (m_crlf) {
            // Rich Edit 1.0 paragraph marks are CRLF (richedit_classes_probe).
            emit_char(u'\n');
            m_last_was_par = true;
        }
    }

    void word(const std::string& w, bool has_num, i32 num) {
        State& s = st();
        const i32 n = has_num ? num : 1;
        const bool on = !has_num || num != 0;
        // Destinations.
        if (w == "fonttbl") { s.dest = Dest::FontTable; return; }
        if (w == "colortbl") { s.dest = Dest::ColorTable; m_color = 0; m_color_set = false; return; }
        if (w == "stylesheet" || w == "info" || w == "header" || w == "footer" || w == "headerl" ||
            w == "headerr" || w == "headerf" || w == "footerl" || w == "footerr" || w == "footerf" ||
            w == "footnote" || w == "xe" || w == "tc" || w == "revtbl" || w == "rsidtbl" ||
            w == "generator" || w == "filetbl" || w == "listtable" || w == "listoverridetable" ||
            w == "themedata" || w == "colorschememapping" || w == "latentstyles" || w == "datastore" ||
            w == "pgdsctbl" || w == "fldtype" || w == "bkmkstart" || w == "bkmkend" || w == "author" ||
            w == "operator" || w == "title" || w == "subject" || w == "keywords" || w == "comment" ||
            w == "doccomm" || w == "company" || w == "creatim" || w == "revtim" || w == "printim" ||
            w == "buptim" || w == "nonshppict" || w == "blipuid" || w == "mmathPr" || w == "background") {
            s.dest = Dest::Skip;
            return;
        }
        if (w == "pict") { note("RTF \\pict pictures (not displayed)"); s.dest = Dest::Skip; return; }
        if (w == "shp" || w == "shpinst" || w == "shppict" || w == "shptxt") {
            note("RTF \\shp drawing objects (not displayed)");
            s.dest = Dest::Skip;
            return;
        }
        if (w == "object") { note("RTF \\object embedded objects (their \\result is shown)"); return; }
        if (w == "objdata" || w == "objclass" || w == "objname") { s.dest = Dest::Skip; return; }
        if (w == "result") { s.dest = Dest::Text; return; }
        if (w == "field") { m_field_depth = static_cast<i32>(m_stack.size()); m_field_inst.clear(); return; }
        if (w == "fldinst") { s.dest = Dest::FieldInst; return; }
        if (w == "fldrslt") { begin_field_result(); return; }
        if (w == "pntext") { s.dest = Dest::PnText; return; }
        if (w == "pn") { s.dest = Dest::Pn; m_pn_before.clear(); m_pn_after.clear(); return; }
        if (w == "pntxtb") { s.dest = Dest::PnTextBefore; return; }
        if (w == "pntxta") { s.dest = Dest::PnTextAfter; return; }
        if (w == "listtext") {
            note("RTF Word lists (\\ls / \\listtable): the \\listtext number text is shown as text");
            return;
        }
        // Document.
        if (w == "ansicpg") { if (has_num) m_doc_cp = static_cast<u32>(num); return; }
        if (w == "ansi") { return; }
        if (w == "mac") { m_doc_cp = 10000; return; }
        if (w == "pc") { m_doc_cp = 437; return; }
        if (w == "pca") { m_doc_cp = 850; return; }
        if (w == "deff") { m_deff = n; return; }
        if (w == "uc") { s.uc = std::max(0, n); return; }
        if (w == "u") {
            flush_bytes();
            emit_char(static_cast<char16_t>(num < 0 ? num + 65536 : num));
            m_skip = s.uc;
            return;
        }
        // Font table entries.
        if (s.dest == Dest::FontTable) {
            if (w == "f") { m_font_index = n; m_fonts[n] = FontEntry{}; return; }
            if (m_font_index < 0) return;
            auto& f = m_fonts[m_font_index];
            if (w == "fcharset") { f.charset = static_cast<u8>(n); return; }
            if (w == "fprq") { f.pitch = static_cast<u8>((f.pitch & 0xF0) | (n & 0x0F)); return; }
            static const std::pair<const char*, u8> kFamilies[] = {
                {"fnil", 0x00}, {"froman", 0x10}, {"fswiss", 0x20}, {"fmodern", 0x30},
                {"fscript", 0x40}, {"fdecor", 0x50}, {"ftech", 0x00}, {"fbidi", 0x00}};
            for (const auto& [name, fam] : kFamilies)
                if (w == name) { f.pitch = static_cast<u8>((f.pitch & 0x0F) | fam); return; }
            if (w == "panose" || w == "falt" || w == "fname" || w == "fontemb" || w == "fontfile")
                s.dest = Dest::Skip;
            return;
        }
        if (s.dest == Dest::ColorTable) {
            if (w == "red") set_color_component(0, n);
            else if (w == "green") set_color_component(8, n);
            else if (w == "blue") set_color_component(16, n);
            return;
        }
        if (s.dest == Dest::Pn) {
            ParaFormat& p = s.pf;
            if (w == "pnlvlblt") { p.numbering = re::PFN_BULLET; return; }
            if (w == "pnlvlbody" || w == "pnlvlcont") { if (p.numbering == 0) p.numbering = re::PFN_ARABIC; return; }
            if (w == "pndec") { p.numbering = re::PFN_ARABIC; return; }
            if (w == "pnlcltr") { p.numbering = re::PFN_LCLETTER; return; }
            if (w == "pnucltr") { p.numbering = re::PFN_UCLETTER; return; }
            if (w == "pnlcrm") { p.numbering = re::PFN_LCROMAN; return; }
            if (w == "pnucrm") { p.numbering = re::PFN_UCROMAN; return; }
            if (w == "pnstart") { p.numbering_start = static_cast<u16>(n); return; }
            if (w == "pnindent") { p.numbering_tab = static_cast<u16>(n); return; }
            if (w == "pnf" || w == "pnfs" || w == "pnb" || w == "pni" || w == "pnql" || w == "pnqc" ||
                w == "pnqr" || w == "pnlvl" || w == "pnsp" || w == "pnhang")
                return;
            return;
        }
        if (s.dest != Dest::Text && s.dest != Dest::FieldInst) return;
        // Special characters.
        static const std::pair<const char*, char16_t> kChars[] = {
            {"tab", u'\t'}, {"bullet", 0x2022}, {"emdash", 0x2014}, {"endash", 0x2013},
            {"lquote", 0x2018}, {"rquote", 0x2019}, {"ldblquote", 0x201C}, {"rdblquote", 0x201D},
            {"emspace", 0x2003}, {"enspace", 0x2002}, {"qmspace", 0x2005}, {"zwj", 0x200D},
            {"zwnj", 0x200C}, {"ltrmark", 0x200E}, {"rtlmark", 0x200F}, {"zwbo", 0x200B}};
        for (const auto& [name, ch] : kChars) {
            if (w == name) {
                flush_bytes();
                emit_char(ch);
                return;
            }
        }
        if (w == "par") { flush_bytes(); par(); return; }
        if (w == "line") { flush_bytes(); emit_char(kVT); return; }
        if (w == "sect") { flush_bytes(); par(); return; }
        if (w == "page") { flush_bytes(); note("RTF \\page breaks (laid out as paragraph ends)"); par(); return; }
        if (w == "column") { flush_bytes(); par(); return; }
        if (w == "cell" || w == "nestcell") {
            flush_bytes();
            note("RTF tables (\\trowd / \\cell / \\row): cells laid out as tab-separated text");
            emit_char(u'\t');
            return;
        }
        if (w == "row" || w == "nestrow") { flush_bytes(); par(); return; }
        if (w == "trowd" || w == "cellx" || w == "intbl" || w == "itap" || w == "trgaph" || w == "trleft" ||
            w == "trqc" || w == "trql" || w == "trqr" || w == "clbrdrt" || w == "clbrdrb" || w == "clbrdrl" ||
            w == "clbrdrr") {
            if (w == "intbl") s.pf.effects |= re::PFE_TABLE;
            note("RTF tables (\\trowd / \\cell / \\row): cells laid out as tab-separated text");
            return;
        }
        if (w == "ls" || w == "ilvl" || w == "listid") {
            note("RTF Word lists (\\ls / \\listtable): the \\listtext number text is shown as text");
            return;
        }
        flush_bytes();
        // Character formatting.
        CharFormat& cf = s.cf;
        if (w == "plain") {
            cf = m_plain;
            s.font = -1;
            if (m_deff >= 0 && m_fonts.count(m_deff)) apply_font(m_deff);
            return;
        }
        if (w == "f") { apply_font(n); return; }
        if (w == "fs") { if (has_num) cf.height = num * 10; return; }
        if (w == "b") { set_effect(re::CFE_BOLD, on); cf.weight = on ? 700 : 400; return; }
        if (w == "i") { set_effect(re::CFE_ITALIC, on); return; }
        if (w == "ul") { set_underline(on ? static_cast<u8>(re::CFU_UNDERLINE) : 0); return; }
        if (w == "ulnone") { set_underline(0); return; }
        static const std::pair<const char*, u32> kUnderlines[] = {
            {"ulw", re::CFU_UNDERLINEWORD}, {"uldb", re::CFU_UNDERLINEDOUBLE}, {"uld", re::CFU_UNDERLINEDOTTED},
            {"uldash", re::CFU_UNDERLINEDASH}, {"uldashd", re::CFU_UNDERLINEDASHDOT},
            {"uldashdd", re::CFU_UNDERLINEDASHDOTDOT}, {"ulwave", re::CFU_UNDERLINEWAVE},
            {"ulth", re::CFU_UNDERLINETHICK}, {"ulhair", re::CFU_UNDERLINEHAIRLINE},
            {"ululdbwave", re::CFU_UNDERLINEDOUBLEWAVE}, {"ulhwave", re::CFU_UNDERLINEHEAVYWAVE},
            {"ulldash", re::CFU_UNDERLINELONGDASH}, {"ulthdash", re::CFU_UNDERLINETHICKDASH},
            {"ulthdashd", re::CFU_UNDERLINETHICKDASHDOT}, {"ulthdashdd", re::CFU_UNDERLINETHICKDASHDOTDOT},
            {"ulthd", re::CFU_UNDERLINETHICKDOTTED}, {"ulthldash", re::CFU_UNDERLINETHICKLONGDASH}};
        for (const auto& [name, type] : kUnderlines)
            if (w == name) { set_underline(on ? static_cast<u8>(type) : 0); return; }
        if (w == "ulc") { cf.underline_color = static_cast<u8>(n & 0x0F); return; }
        if (w == "strike" || w == "striked") { set_effect(re::CFE_STRIKEOUT, on); return; }
        if (w == "v") { set_effect(re::CFE_HIDDEN, on); return; }
        if (w == "caps") { set_effect(re::CFE_ALLCAPS, on); return; }
        if (w == "scaps") { set_effect(re::CFE_SMALLCAPS, on); return; }
        if (w == "outl") { set_effect(re::CFE_OUTLINE, on); return; }
        if (w == "shad") { set_effect(re::CFE_SHADOW, on); return; }
        if (w == "embo") { set_effect(re::CFE_EMBOSS, on); return; }
        if (w == "impr") { set_effect(re::CFE_IMPRINT, on); return; }
        if (w == "protect") { set_effect(re::CFE_PROTECTED, on); return; }
        if (w == "revised") { set_effect(re::CFE_REVISED, on); return; }
        if (w == "disabled") { set_effect(re::CFE_DISABLED, on); return; }
        if (w == "sub") { cf.effects = (cf.effects & ~re::CFM_SUBSCRIPT) | re::CFE_SUBSCRIPT; return; }
        if (w == "super") { cf.effects = (cf.effects & ~re::CFM_SUBSCRIPT) | re::CFE_SUPERSCRIPT; return; }
        if (w == "nosupersub") { cf.effects &= ~re::CFM_SUBSCRIPT; return; }
        if (w == "up") { cf.offset = (has_num ? num : 6) * 10; return; }
        if (w == "dn") { cf.offset = -(has_num ? num : 6) * 10; return; }
        if (w == "cf") {
            if (auto c = color_at(n)) { cf.color = *c; cf.effects &= ~re::CFE_AUTOCOLOR; }
            else { cf.color = 0; cf.effects |= re::CFE_AUTOCOLOR; }
            return;
        }
        if (w == "cb" || w == "highlight" || w == "chcbpat") {
            if (auto c = color_at(n)) { cf.back = *c; cf.effects &= ~re::CFE_AUTOBACKCOLOR; }
            else { cf.back = 0; cf.effects |= re::CFE_AUTOBACKCOLOR; }
            return;
        }
        if (w == "lang") { if (has_num) cf.lcid = static_cast<u32>(num); return; }
        if (w == "expndtw") { cf.spacing = static_cast<i16>(n); return; }
        if (w == "expnd") { cf.spacing = static_cast<i16>(n * 5); return; }
        if (w == "kerning") { cf.kerning = static_cast<u16>(n * 10); return; }
        if (w == "animtext") { cf.animation = static_cast<u8>(n); return; }
        if (w == "revauth") { cf.rev_author = static_cast<u8>(n); return; }
        if (w == "charscalex" || w == "langfe" || w == "langnp" || w == "langfenp" || w == "loch" ||
            w == "hich" || w == "dbch" || w == "cs" || w == "insrsid" || w == "charrsid" || w == "rtlch" ||
            w == "ltrch" || w == "alang" || w == "af" || w == "afs" || w == "noproof" || w == "cgrid" ||
            w == "crauth" || w == "crdate" || w == "fcs")
            return;
        // Paragraph formatting.
        ParaFormat& pf = s.pf;
        if (w == "pard") {
            pf = m_base_pf;
            m_tab_align = 0;
            m_tab_leader = 0;
            return;
        }
        if (w == "ql") { pf.alignment = re::PFA_LEFT; return; }
        if (w == "qr") { pf.alignment = re::PFA_RIGHT; return; }
        if (w == "qc") { pf.alignment = re::PFA_CENTER; return; }
        if (w == "qj" || w == "qd") { pf.alignment = re::PFA_JUSTIFY; return; }
        if (w == "li") { m_li = n; pf.start_indent = m_li + m_fi; return; }
        if (w == "fi") { m_fi = n; pf.start_indent = m_li + m_fi; pf.offset = -m_fi; return; }
        if (w == "ri") { pf.right_indent = n; return; }
        if (w == "sb") { pf.space_before = n; return; }
        if (w == "sa") { pf.space_after = n; return; }
        if (w == "sl") { m_sl = n; apply_line_spacing(pf); return; }
        if (w == "slmult") { m_slmult = n; apply_line_spacing(pf); return; }
        if (w == "tqr") { m_tab_align = 2; return; }
        if (w == "tqc") { m_tab_align = 1; return; }
        if (w == "tqdec") { m_tab_align = 3; return; }
        if (w == "tldot") { m_tab_leader = 1; return; }
        if (w == "tlhyph") { m_tab_leader = 2; return; }
        if (w == "tlul") { m_tab_leader = 3; return; }
        if (w == "tlth") { m_tab_leader = 4; return; }
        if (w == "tleq") { m_tab_leader = 5; return; }
        if (w == "tx" || w == "tb") { add_tab(n); return; }
        if (w == "keep") { pf.effects = on ? (pf.effects | re::PFE_KEEP) : (pf.effects & ~re::PFE_KEEP); return; }
        if (w == "keepn") { pf.effects = on ? (pf.effects | re::PFE_KEEPNEXT) : (pf.effects & ~re::PFE_KEEPNEXT); return; }
        if (w == "pagebb") { pf.effects |= re::PFE_PAGEBREAKBEFORE; return; }
        if (w == "noline") { pf.effects |= re::PFE_NOLINENUMBER; return; }
        if (w == "nowidctlpar") { pf.effects |= re::PFE_NOWIDOWCONTROL; return; }
        if (w == "widctlpar") { pf.effects &= ~re::PFE_NOWIDOWCONTROL; return; }
        if (w == "hyphpar") { pf.effects = on ? (pf.effects & ~re::PFE_DONOTHYPHEN) : (pf.effects | re::PFE_DONOTHYPHEN); return; }
        if (w == "rtlpar") { pf.effects |= re::PFE_RTLPARA; return; }
        if (w == "ltrpar") { pf.effects &= ~re::PFE_RTLPARA; return; }
        if (w == "sbys") { pf.effects |= re::PFE_SIDEBYSIDE; return; }
        if (w == "s") { pf.style = static_cast<i16>(n); return; }
        if (w == "outlinelevel") { pf.outline_level = static_cast<u8>(n); return; }
        if (w == "shading") { pf.shading_weight = static_cast<u16>(n); return; }
        // Known document / section / view words with no model.
        return;
    }

    void apply_line_spacing(ParaFormat& pf) {
        if (m_sl == 0) {
            pf.line_spacing_rule = 0;
            pf.line_spacing = 0;
        } else if (m_slmult == 1) {
            if (m_sl == 240) { pf.line_spacing_rule = 0; pf.line_spacing = 0; }
            else if (m_sl == 360) { pf.line_spacing_rule = 1; pf.line_spacing = 0; }
            else if (m_sl == 480) { pf.line_spacing_rule = 2; pf.line_spacing = 0; }
            else { pf.line_spacing_rule = 5; pf.line_spacing = m_sl / 12; }
        } else if (m_sl > 0) {
            pf.line_spacing_rule = 3;
            pf.line_spacing = m_sl;
        } else {
            pf.line_spacing_rule = 4;
            pf.line_spacing = -m_sl;
        }
    }

    void control() {
        ++m_pos;  // backslash
        if (m_pos >= m_in.size()) return;
        const char c = m_in[m_pos];
        if (std::isalpha(static_cast<unsigned char>(c))) {
            std::string w;
            while (m_pos < m_in.size() && std::isalpha(static_cast<unsigned char>(m_in[m_pos]))) w.push_back(m_in[m_pos++]);
            bool has_num = false;
            bool neg = false;
            i64 num = 0;
            if (m_pos < m_in.size() && m_in[m_pos] == '-') { neg = true; ++m_pos; }
            while (m_pos < m_in.size() && std::isdigit(static_cast<unsigned char>(m_in[m_pos]))) {
                has_num = true;
                num = num * 10 + (m_in[m_pos++] - '0');
                if (num > 0x7FFFFFFF) num = 0x7FFFFFFF;
            }
            if (m_pos < m_in.size() && m_in[m_pos] == ' ') ++m_pos;
            const bool star = m_star;
            m_star = false;
            // Text before a control word belongs before it (a colour table's
            // ";" ends an entry before the next \red).
            if (w != "u" && m_skip == 0) flush_bytes();
            if (m_skip > 0 && w != "u") {
                // A control word stands for one skipped character after \u.
                --m_skip;
                return;
            }
            const usize before = m_unknown_marker;
            (void)before;
            if (star && !known_star_destination(w)) {
                st().dest = Dest::Skip;
                return;
            }
            word(w, has_num, static_cast<i32>(neg ? -num : num));
            return;
        }
        ++m_pos;
        switch (c) {
        case '\\': case '{': case '}':
            if (m_skip > 0) { --m_skip; return; }
            text_byte(static_cast<u8>(c));
            return;
        case '*': m_star = true; return;
        case '\'': {
            if (m_pos + 2 > m_in.size()) return;
            const auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            const int hi = hex(m_in[m_pos]), lo = hex(m_in[m_pos + 1]);
            m_pos += 2;
            if (hi < 0 || lo < 0) return;
            text_byte(static_cast<u8>(hi * 16 + lo));
            return;
        }
        case '~': flush_bytes(); if (m_skip > 0) { --m_skip; return; } emit_char(0x00A0); return;
        case '-': flush_bytes(); if (m_skip > 0) { --m_skip; return; } emit_char(0x00AD); return;
        case '_': flush_bytes(); if (m_skip > 0) { --m_skip; return; } emit_char(0x2011); return;
        case '\r': case '\n': flush_bytes(); par(); return;
        case '\t': flush_bytes(); emit_char(u'\t'); return;
        default: return;  // \| \: and other formula / index symbols
        }
    }

    static bool known_star_destination(const std::string& w) {
        return w == "fldinst" || w == "pn" || w == "pntxta" || w == "pntxtb" || w == "shpinst";
    }

    std::string_view m_in;
    usize m_pos = 0;
    CharFormat m_plain;
    ParaFormat m_base_pf;
    u32 m_doc_cp;
    bool m_whole;
    bool m_crlf;
    Fragment& m_out;
    std::vector<State> m_stack;
    std::vector<u8> m_bytes;
    i32 m_skip = 0;
    bool m_star = false;
    i32 m_depth_opened = 0;
    usize m_unknown_marker = 0;
    std::map<i32, FontEntry> m_fonts;
    i32 m_font_index = -1;
    i32 m_deff = -1;
    std::vector<std::optional<u32>> m_colors;
    u32 m_color = 0;
    bool m_color_set = false;
    i32 m_field_depth = 0;
    std::u16string m_field_inst;
    bool m_field_inst_done = false;
    std::u16string m_pn_before, m_pn_after;
    i32 m_li = 0, m_fi = 0, m_sl = 0, m_slmult = 0;
    u32 m_tab_align = 0, m_tab_leader = 0;
    bool m_last_was_par = false;
    ParaFormat m_last_pf;
    std::vector<std::string> m_unsupported;
};

} // namespace

RtfReadResult read_rtf(std::string_view bytes, const CharFormat& plain, const ParaFormat& base_pf, bool whole,
                       u32 code_page, Fragment& out, bool crlf_paragraphs) {
    out = Fragment{};
    RtfReader r(bytes, plain, base_pf, code_page, whole, out, crlf_paragraphs);
    return r.run();
}

// =============================================================================
// RTF writer
// =============================================================================

namespace {

struct Writer {
    std::string out;
    bool need_delim = false;
    void cw(const std::string& w) { out += '\\'; out += w; need_delim = true; }
    void cw(const std::string& w, i32 n) { out += '\\'; out += w; out += std::to_string(n); need_delim = true; }
    void raw(const std::string& s) { out += s; need_delim = false; }
    void text(char c) {
        if (need_delim) out += ' ';
        need_delim = false;
        out += c;
    }
};

} // namespace

std::string write_rtf(const Document& doc, i32 a, i32 b, const RtfWriteOptions& opt) {
    a = std::clamp(a, 0, doc.length() + 1);
    b = std::clamp(b, a, doc.length() + 1);
    // Fonts and colours in order of first use.
    std::vector<const CharFormat*> fonts;
    std::vector<u32> colors;
    auto font_index = [&](const CharFormat& cf) -> i32 {
        for (usize i = 0; i < fonts.size(); ++i)
            if (fonts[i]->face == cf.face && fonts[i]->charset == cf.charset && fonts[i]->pitch == cf.pitch)
                return static_cast<i32>(i);
        fonts.push_back(&cf);
        return static_cast<i32>(fonts.size() - 1);
    };
    auto color_index = [&](u32 c) -> i32 {
        for (usize i = 0; i < colors.size(); ++i)
            if (colors[i] == c) return static_cast<i32>(i + 1);
        colors.push_back(c);
        return static_cast<i32>(colors.size());
    };
    bool any_link = false;
    for (i32 i = a; i < b; ++i) {
        const CharFormat& cf = doc.char_format(i);
        (void)font_index(cf);
        if (!(cf.effects & re::CFE_AUTOCOLOR)) (void)color_index(cf.color);
        if (!(cf.effects & re::CFE_AUTOBACKCOLOR)) (void)color_index(cf.back);
        if ((cf.effects & re::CFE_LINKPROTECTED) && !(cf.effects & re::CFE_HIDDEN)) any_link = true;
    }
    if (fonts.empty()) (void)font_index(doc.char_format(a));
    const i32 link_color = any_link ? color_index(0x00FF0000u) : 0;

    Writer w;
    w.raw("{\\rtf1\\ansi\\ansicpg" + std::to_string(opt.utf8 ? 65001 : opt.code_page) + "\\deff0\\nouicompat{\\fonttbl");
    static const char* kFamilies[] = {"fnil", "froman", "fswiss", "fmodern", "fscript", "fdecor"};
    for (usize i = 0; i < fonts.size(); ++i) {
        const CharFormat& f = *fonts[i];
        std::string e = "{\\f" + std::to_string(i);
        const u32 fam = (f.pitch >> 4) & 0x0F;
        e += "\\";
        e += fam < 6 ? kFamilies[fam] : "fnil";
        if (f.pitch & 0x0F) e += "\\fprq" + std::to_string(f.pitch & 0x0F);
        if (f.charset != 1) e += "\\fcharset" + std::to_string(f.charset);
        e += " ";
        for (char16_t c : f.face) {
            if (c < 0x80) e += static_cast<char>(c);
            else e += "\\u" + std::to_string(static_cast<i16>(c)) + "?";
        }
        e += ";}";
        w.raw(e);
    }
    w.raw("}\r\n");
    if (!colors.empty()) {
        std::string t = "{\\colortbl ;";
        for (u32 c : colors)
            t += "\\red" + std::to_string(c & 0xFF) + "\\green" + std::to_string((c >> 8) & 0xFF) + "\\blue" +
                 std::to_string((c >> 16) & 0xFF) + ";";
        t += "}\r\n";
        w.raw(t);
    }
    w.raw("{\\*\\generator Riched20 10.0." + std::to_string(opt.os_build) + "}\\viewkind4\\uc1 \r\n");

    const ParaFormat base = default_para_format();
    CharFormat cur = default_char_format();
    cur.face.clear();
    i32 cur_font = -1;
    bool lang_written = false;
    std::optional<ParaFormat> cur_pf;
    bool in_link = false;
    auto write_pf = [&](const ParaFormat& pf) {
        if (cur_pf) w.raw("\r\n");
        w.cw("pard");
        if (pf.alignment == re::PFA_CENTER) w.cw("qc");
        else if (pf.alignment == re::PFA_RIGHT) w.cw("qr");
        else if (pf.alignment == re::PFA_JUSTIFY) w.cw("qj");
        const i32 fi = -pf.offset;
        const i32 li = pf.start_indent - fi;
        if (pf.numbering == re::PFN_BULLET) {
            w.raw("{\\pntext\\f0 \\'B7\\tab}{\\*\\pn\\pnlvlblt\\pnf0\\pnindent0{\\pntxtb\\'B7}}");
        }
        if (fi) w.cw("fi", fi);
        if (li) w.cw("li", li);
        if (pf.right_indent) w.cw("ri", pf.right_indent);
        if (pf.space_before) w.cw("sb", pf.space_before);
        if (pf.space_after) w.cw("sa", pf.space_after);
        switch (pf.line_spacing_rule) {
        case 1: w.cw("sl", 360); w.cw("slmult", 1); break;
        case 2: w.cw("sl", 480); w.cw("slmult", 1); break;
        case 3: w.cw("sl", pf.line_spacing); w.cw("slmult", 0); break;
        case 4: w.cw("sl", -pf.line_spacing); w.cw("slmult", 0); break;
        case 5: w.cw("sl", pf.line_spacing * 12); w.cw("slmult", 1); break;
        default: break;
        }
        for (i32 t : pf.tabs) {
            const i32 align = (t >> 24) & 0x0F, leader = (t >> 28) & 0x0F;
            if (align == 1) w.cw("tqc");
            else if (align == 2) w.cw("tqr");
            else if (align == 3) w.cw("tqdec");
            static const char* kLeaders[] = {nullptr, "tldot", "tlhyph", "tlul", "tlth", "tleq"};
            if (leader > 0 && leader < 6) w.cw(kLeaders[leader]);
            w.cw("tx", t & 0x00FFFFFF);
        }
        if (pf.effects & re::PFE_RTLPARA) w.cw("rtlpar");
        if (pf.effects & re::PFE_KEEP) w.cw("keep");
        if (pf.effects & re::PFE_KEEPNEXT) w.cw("keepn");
        if (pf.effects & re::PFE_PAGEBREAKBEFORE) w.cw("pagebb");
        cur_pf = pf;
        (void)base;
    };
    auto write_cf = [&](const CharFormat& cf) {
        const i32 fi = font_index(cf);
        if (fi != cur_font) { w.cw("f", fi); cur_font = fi; }
        if (cf.height != cur.height) w.cw("fs", cf.height / 10);
        if (!lang_written || cf.lcid != cur.lcid) { w.cw("lang", static_cast<i32>(cf.lcid)); lang_written = true; }
        const auto flag = [&](u32 bit, const char* on, const char* off) {
            if ((cf.effects & bit) != (cur.effects & bit)) {
                if (cf.effects & bit) w.cw(on);
                else w.cw(off);
            }
        };
        flag(re::CFE_BOLD, "b", "b0");
        flag(re::CFE_ITALIC, "i", "i0");
        if ((cf.effects & re::CFE_UNDERLINE) != (cur.effects & re::CFE_UNDERLINE) ||
            ((cf.effects & re::CFE_UNDERLINE) && cf.underline_type != cur.underline_type)) {
            if (!(cf.effects & re::CFE_UNDERLINE)) w.cw("ulnone");
            else if (cf.underline_type == re::CFU_UNDERLINEDOUBLE) w.cw("uldb");
            else if (cf.underline_type == re::CFU_UNDERLINEDOTTED) w.cw("uld");
            else if (cf.underline_type == re::CFU_UNDERLINEWORD) w.cw("ulw");
            else if (cf.underline_type == re::CFU_UNDERLINEWAVE) w.cw("ulwave");
            else if (cf.underline_type == re::CFU_UNDERLINEDASH) w.cw("uldash");
            else if (cf.underline_type == re::CFU_UNDERLINETHICK) w.cw("ulth");
            else w.cw("ul");
        }
        flag(re::CFE_STRIKEOUT, "strike", "strike0");
        flag(re::CFE_HIDDEN, "v", "v0");
        flag(re::CFE_ALLCAPS, "caps", "caps0");
        flag(re::CFE_SMALLCAPS, "scaps", "scaps0");
        flag(re::CFE_PROTECTED, "protect", "protect0");
        flag(re::CFE_OUTLINE, "outl", "outl0");
        flag(re::CFE_SHADOW, "shad", "shad0");
        flag(re::CFE_EMBOSS, "embo", "embo0");
        flag(re::CFE_IMPRINT, "impr", "impr0");
        if ((cf.effects & re::CFM_SUBSCRIPT) != (cur.effects & re::CFM_SUBSCRIPT)) {
            if (cf.effects & re::CFE_SUBSCRIPT) w.cw("sub");
            else if (cf.effects & re::CFE_SUPERSCRIPT) w.cw("super");
            else w.cw("nosupersub");
        }
        if (cf.offset != cur.offset) {
            if (cf.offset > 0) w.cw("up", cf.offset / 10);
            else if (cf.offset < 0) w.cw("dn", -cf.offset / 10);
            else w.cw("up", 0);
        }
        const bool auto_c = cf.effects & re::CFE_AUTOCOLOR, cur_auto_c = cur.effects & re::CFE_AUTOCOLOR;
        if (auto_c != cur_auto_c || (!auto_c && cf.color != cur.color)) w.cw("cf", auto_c ? 0 : color_index(cf.color));
        const bool auto_b = cf.effects & re::CFE_AUTOBACKCOLOR, cur_auto_b = cur.effects & re::CFE_AUTOBACKCOLOR;
        if (auto_b != cur_auto_b || (!auto_b && cf.back != cur.back))
            w.cw("highlight", auto_b ? 0 : color_index(cf.back));
        if (cf.spacing != cur.spacing) w.cw("expndtw", cf.spacing);
        cur = cf;
    };
    auto put_char = [&](char16_t c) {
        if (c == u'\\' || c == u'{' || c == u'}') { w.text('\\'); w.out += static_cast<char>(c); return; }
        if (c == u'\t') { w.cw("tab"); return; }
        if (c == kVT) { w.cw("line"); return; }
        if (c == 0x00A0) { w.raw("\\~"); return; }
        if (c == 0x00AD) { w.raw("\\-"); return; }
        if (c == 0x2011) { w.raw("\\_"); return; }
        if (c >= 0x20 && c < 0x80) { w.text(static_cast<char>(c)); return; }
        if (opt.utf8) {
            const u16 u = c;
            std::vector<u8> buf(8);
            const auto r = codepage::wide_to_multi_byte(codepage::kCpUtf8, 0, &u, 1, buf.data(), buf.size(), nullptr, false);
            for (u32 i = 0; i < r.count; ++i) w.text(static_cast<char>(buf[i]));
            return;
        }
        // The document code page when it holds the character, else \u.
        const u16 u = c;
        u8 bytes[4] = {};
        const auto r = codepage::wide_to_multi_byte(opt.code_page, 0x400 /*WC_NO_BEST_FIT_CHARS*/, &u, 1, bytes, 4,
                                                    nullptr, true);
        if (r.count > 0 && !r.used_default) {
            for (u32 i = 0; i < r.count; ++i) {
                char hex[8];
                std::snprintf(hex, sizeof hex, "\\'%02x", bytes[i]);
                w.raw(hex);
            }
            return;
        }
        w.raw("\\u" + std::to_string(static_cast<i16>(c)) + "?");
    };
    i32 i = a;
    while (i < b) {
        const ParaFormat& pf = doc.para_format(i);
        if (!cur_pf || !(pf == *cur_pf)) write_pf(pf);
        const CharFormat& cf = doc.char_format(i);
        const char16_t c = doc.at(i);
        // A protected (friendly-name) link: write the field.
        if ((cf.effects & re::CFE_LINKPROTECTED) && (cf.effects & re::CFE_HIDDEN) && !in_link) {
            std::string inst;
            i32 j = i;
            while (j < b && (doc.char_format(j).effects & re::CFE_HIDDEN) &&
                   (doc.char_format(j).effects & re::CFE_LINKPROTECTED)) {
                const char16_t ic = doc.at(j);
                inst += ic < 0x80 ? static_cast<char>(ic) : '?';
                ++j;
            }
            w.raw("{{\\field{\\*\\fldinst{" + inst + "}}{\\fldrslt{\\ul\\cf" + std::to_string(link_color) + " ");
            while (j < b && (doc.char_format(j).effects & re::CFE_LINKPROTECTED) &&
                   !(doc.char_format(j).effects & re::CFE_HIDDEN) && doc.at(j) != kCR) {
                put_char(doc.at(j));
                ++j;
            }
            w.raw("}}}}");
            i = j;
            continue;
        }
        if (c == kCR) {
            // The paragraph mark carries its own character format.
            CharFormat mark = cf;
            mark.effects &= ~(re::CFE_LINK | re::CFE_LINKPROTECTED);
            CharFormat now = cur;
            now.effects &= ~(re::CFE_LINK | re::CFE_LINKPROTECTED);
            if (!(mark == now) && !cur.face.empty()) write_cf(mark);
            w.cw("par");
            w.raw("\r\n");
            ++i;
            continue;
        }
        CharFormat shown = cf;
        shown.effects &= ~(re::CFE_LINK | re::CFE_LINKPROTECTED);
        CharFormat cmp = cur;
        cmp.effects &= ~(re::CFE_LINK | re::CFE_LINKPROTECTED);
        if (!(shown == cmp) || cur.face.empty()) write_cf(shown);
        put_char(c);
        ++i;
    }
    w.raw("}\r\n");
    w.out.push_back('\0');  // measured: the stream ends with a NUL
    return w.out;
}

// =============================================================================
// Links
// =============================================================================

namespace {

const std::u16string kDefaultSchemes[] = {u"callto", u"file", u"ftp", u"gopher", u"http", u"https", u"mailto",
                                          u"news", u"notes", u"nntp", u"onenote", u"outlook", u"prospero",
                                          u"tel", u"telnet", u"wais", u"webcal"};

bool url_char(char16_t c, bool east_asian) {
    if (c <= 0x20 || c == kCR || c == kVT || c == 0x7F) return false;
    if (c == u'<' || c == u'>' || c == u'"') return false;
    if (c >= 0x80 && !east_asian) return c < 0x2E80;  // non-East-Asian letters belong to IRIs
    return true;
}

bool ascii_alpha(char16_t c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'); }

char16_t lower(char16_t c) { return (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c; }

} // namespace

bool detect_links(Document& doc, const UrlDetect& d) {
    const std::u16string& t = doc.text();
    const i32 n = doc.length();
    std::vector<bool> link(static_cast<usize>(n), false);
    const bool ea = (d.flags & re::AURL_ENABLEEAURLS) != 0;
    auto mark = [&](i32 a, i32 b) {
        for (i32 i = a; i < b; ++i) link[static_cast<usize>(i)] = true;
    };
    // Trailing punctuation is not part of the link.
    auto trim = [&](i32 a, i32 b) {
        while (b > a) {
            const char16_t c = t[static_cast<usize>(b - 1)];
            if (c == u'.' || c == u',' || c == u';' || c == u':' || c == u'!' || c == u'?' || c == u')' ||
                c == u']' || c == u'\'')
                --b;
            else
                break;
        }
        return b;
    };
    if (d.flags & (re::AURL_ENABLEURL | re::AURL_ENABLEEAURLS)) {
        const auto& schemes = d.schemes;
        for (i32 i = 0; i < n; ++i) {
            if (i > 0 && (ascii_alpha(t[static_cast<usize>(i - 1)]) || t[static_cast<usize>(i - 1)] == u'.'))
                continue;
            if (!ascii_alpha(t[static_cast<usize>(i)])) continue;
            auto match = [&](const std::u16string& s) {
                if (i + static_cast<i32>(s.size()) >= n) return false;
                for (usize k = 0; k < s.size(); ++k)
                    if (lower(t[static_cast<usize>(i) + k]) != lower(s[k])) return false;
                return t[static_cast<usize>(i) + s.size()] == u':';
            };
            i32 scheme_len = -1;
            if (schemes.empty()) {
                for (const auto& s : kDefaultSchemes)
                    if (match(s)) { scheme_len = static_cast<i32>(s.size()); break; }
            } else {
                for (const auto& s : schemes)
                    if (match(s)) { scheme_len = static_cast<i32>(s.size()); break; }
            }
            if (scheme_len < 0) continue;
            i32 e = i + scheme_len + 1;
            while (e < n && url_char(t[static_cast<usize>(e)], ea)) ++e;
            e = trim(i, e);
            if (e > i + scheme_len + 1) {
                mark(i, e);
                i = e;
            }
        }
    }
    if (d.flags & re::AURL_ENABLEEMAILADDR) {
        for (i32 i = 0; i < n; ++i) {
            if (t[static_cast<usize>(i)] != u'@') continue;
            i32 a = i;
            while (a > 0 && (std::iswalnum(t[static_cast<usize>(a - 1)]) || t[static_cast<usize>(a - 1)] == u'.' ||
                             t[static_cast<usize>(a - 1)] == u'_' || t[static_cast<usize>(a - 1)] == u'-' ||
                             t[static_cast<usize>(a - 1)] == u'+'))
                --a;
            i32 e = i + 1;
            bool dot = false;
            while (e < n && (std::iswalnum(t[static_cast<usize>(e)]) || t[static_cast<usize>(e)] == u'.' ||
                             t[static_cast<usize>(e)] == u'-')) {
                if (t[static_cast<usize>(e)] == u'.') dot = true;
                ++e;
            }
            e = trim(i + 1, e);
            if (a < i && e > i + 1 && dot) mark(a, e);
        }
    }
    if (d.flags & re::AURL_ENABLEDRIVELETTERS) {
        for (i32 i = 0; i + 2 < n; ++i) {
            if (!ascii_alpha(t[static_cast<usize>(i)]) || t[static_cast<usize>(i) + 1] != u':' ||
                (t[static_cast<usize>(i) + 2] != u'\\' && t[static_cast<usize>(i) + 2] != u'/'))
                continue;
            if (i > 0 && url_char(t[static_cast<usize>(i - 1)], true)) continue;
            i32 e = i + 3;
            while (e < n && url_char(t[static_cast<usize>(e)], true)) ++e;
            e = trim(i, e);
            mark(i, e);
            i = e;
        }
    }
    // Apply: detected text gains CFE_LINK; unprotected text that does not
    // match loses it.
    bool changed = false;
    i32 i = 0;
    while (i < n) {
        const bool want = link[static_cast<usize>(i)];
        const CharFormat& cf = doc.char_format(i);
        const bool protected_link = (cf.effects & re::CFE_LINKPROTECTED) != 0;
        const bool has = (cf.effects & re::CFE_LINK) != 0;
        i32 j = i + 1;
        while (j < n && link[static_cast<usize>(j)] == want &&
               ((doc.char_format(j).effects & re::CFE_LINK) != 0) == has &&
               ((doc.char_format(j).effects & re::CFE_LINKPROTECTED) != 0) == protected_link)
            ++j;
        if (!protected_link && want != has) {
            doc.set_char_effect(i, j, re::CFE_LINK, want);
            changed = true;
        }
        i = j;
    }
    return changed;
}

std::optional<std::pair<i32, i32>> link_range(const Document& doc, i32 cp) {
    if (cp < 0 || cp >= doc.length()) return std::nullopt;
    if (!(doc.char_format(cp).effects & re::CFE_LINK)) return std::nullopt;
    i32 a = cp, b = cp + 1;
    while (a > 0 && (doc.char_format(a - 1).effects & re::CFE_LINK)) --a;
    while (b < doc.length() && (doc.char_format(b).effects & re::CFE_LINK)) ++b;
    return std::make_pair(a, b);
}

// =============================================================================
// Search and word breaks
// =============================================================================

u32 classify(char16_t c) {
    // Learn EM_FINDWORDBREAK / WBF_*: whitespace breaks lines and is white
    // (measured: a space classifies as 0x32).
    if (c == u' ' || c == u'\t' || c == 0x3000) return 2 | re::WBF_ISWHITE | re::WBF_BREAKLINE;
    if (c == kCR || c == kVT || c == u'\n') return 3 | re::WBF_ISWHITE | re::WBF_BREAKLINE;
    if (std::iswalnum(c) || c == u'_' || c == u'\'' || c >= 0x00C0) return 0;
    return 1;
}

bool is_delimiter(char16_t c) { return (classify(c) & re::WBF_ISWHITE) != 0; }

namespace {
u32 word_class(char16_t c) { return classify(c) & re::WBF_CLASS; }
} // namespace

i32 word_break(const Document& doc, u32 code, i32 cp) {
    const i32 n = doc.length();
    cp = std::clamp(cp, 0, n);
    const auto ch = [&](i32 i) { return doc.at(i); };
    switch (code) {
    case re::WB_CLASSIFY: return cp < n ? static_cast<i32>(classify(ch(cp))) : 0;
    case re::WB_ISDELIMITER: return cp < n && is_delimiter(ch(cp)) ? 1 : 0;
    case re::WB_LEFT: case re::WB_MOVEWORDLEFT: {
        // The start of the word before @p cp (measured: from 7 after
        // "line 0\r" the move lands on the CR at 6).
        i32 i = cp;
        if (i == 0) return 0;
        --i;
        const u32 k = word_class(ch(i));
        if (k == 2) {
            while (i > 0 && word_class(ch(i - 1)) == 2) --i;
            if (i == 0) return 0;
            --i;
            const u32 k2 = word_class(ch(i));
            if (k2 == 3) return i;
            while (i > 0 && word_class(ch(i - 1)) == k2) --i;
            return i;
        }
        if (k == 3) return i;
        while (i > 0 && word_class(ch(i - 1)) == k) --i;
        return i;
    }
    case re::WB_RIGHT: case re::WB_MOVEWORDRIGHT: {
        // The start of the next word (measured: from 2 in "line 0" -> 5).
        i32 i = cp;
        if (i >= n) return n;
        const u32 k = word_class(ch(i));
        if (k == 3) return i + 1;
        while (i < n && word_class(ch(i)) == k && k != 2) ++i;
        while (i < n && word_class(ch(i)) == 2) ++i;
        return i;
    }
    case re::WB_LEFTBREAK: {
        i32 i = cp;
        while (i > 0 && !is_delimiter(ch(i - 1))) --i;
        return i;
    }
    case re::WB_RIGHTBREAK: {
        i32 i = cp;
        while (i < n && !is_delimiter(ch(i))) ++i;
        return i;
    }
    default: return 0;
    }
}

std::pair<i32, i32> word_at(const Document& doc, i32 cp) {
    const i32 n = doc.length();
    if (n == 0) return {0, 0};
    cp = std::clamp(cp, 0, n - 1);
    const u32 k = word_class(doc.at(cp));
    if (k == 3) return {cp, cp + 1};
    i32 a = cp, b = cp + 1;
    while (a > 0 && word_class(doc.at(a - 1)) == k) --a;
    while (b < n && word_class(doc.at(b)) == k) ++b;
    // A word takes its trailing spaces (Word selection semantics).
    if (k != 2)
        while (b < n && word_class(doc.at(b)) == 2) ++b;
    return {a, b};
}

std::optional<std::pair<i32, i32>> find_text(const Document& doc, i32 from, i32 to, std::u16string_view what,
                                             bool down, bool match_case, bool whole_word) {
    const i32 n = doc.length();
    if (what.empty()) return std::nullopt;
    const auto eq = [&](char16_t a, char16_t b) {
        if (match_case) return a == b;
        return std::towlower(a) == std::towlower(b);
    };
    const i32 len = static_cast<i32>(what.size());
    const auto match_at = [&](i32 i) {
        if (i < 0 || i + len > n) return false;
        for (i32 k = 0; k < len; ++k)
            if (!eq(doc.at(i + k), what[static_cast<usize>(k)])) return false;
        if (whole_word) {
            const auto is_word = [](char16_t c) { return std::iswalnum(c) || c == u'_'; };
            if (i > 0 && is_word(doc.at(i - 1)) && is_word(what.front())) return false;
            if (i + len < n && is_word(doc.at(i + len)) && is_word(what.back())) return false;
        }
        return true;
    };
    if (down) {
        const i32 start = std::clamp(from, 0, n);
        const i32 stop = (to < 0 || to > n) ? n : to;
        for (i32 i = start; i + len <= stop; ++i)
            if (match_at(i)) return std::make_pair(i, i + len);
        return std::nullopt;
    }
    // Up: the match nearest before @p from, not before @p to.
    const i32 start = (from < 0 || from > n) ? n : from;
    const i32 stop = std::clamp(to, 0, n);
    for (i32 i = start - len; i >= stop; --i)
        if (match_at(i)) return std::make_pair(i, i + len);
    return std::nullopt;
}

std::u16string text_of(const Document& doc, i32 a, i32 b, bool crlf, bool no_hidden) {
    a = std::clamp(a, 0, doc.length() + 1);
    b = std::clamp(b, a, doc.length() + 1);
    std::u16string out;
    out.reserve(static_cast<usize>(b - a));
    for (i32 i = a; i < b; ++i) {
        if (no_hidden && (doc.char_format(i).effects & re::CFE_HIDDEN)) continue;
        const char16_t c = doc.at(i);
        if (crlf && (c == kCR || c == kVT)) {
            out += u"\r\n";
            continue;
        }
        out.push_back(c);
    }
    return out;
}

} // namespace richedit
} // namespace vitreo::winapi::user32
