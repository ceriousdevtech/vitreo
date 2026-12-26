#pragma once
/// @file richedit_model.hpp
/// @brief The Rich Edit document model user32's rich edit class procedure
///        (control_richedit.cpp) edits, lays out and paints.
///
/// Contract: Learn "Rich Edit" (messages, CHARFORMAT2, PARAFORMAT2,
/// EDITSTREAM, "About Rich Edit Controls") with constants and structure
/// layouts generated from the Windows SDK (sdk_richedit.hpp). What Learn
/// leaves open was measured on Windows 11 by
/// tools/oracle_probe/richedit_model_probe.c (tests/oracle_data/
/// richedit_model_probe{32,64}.expected):
///  - text is stored with CR (U+000D) paragraph marks and VT (U+000B) line
///    breaks (RTF \line); WM_SETTEXT folds CRLF, LF and CR into one CR; a
///    final paragraph mark always exists but is not counted (GTL_DEFAULT,
///    EM_GETTEXTEX, EM_LINEINDEX), while EM_GETLINE copies it;
///  - the default character format is 9.75 point Segoe UI (yHeight 195),
///    CFE_AUTOCOLOR | CFE_AUTOBACKCOLOR, weight 400, LCID 0x409, underline
///    type CFU_UNDERLINE; the default paragraph is PFA_LEFT, sStyle -1,
///    bOutlineLevel 1, everything else 0;
///  - a full-document RTF stream's last \par merges with the final mark;
///  - a HYPERLINK field is stored as its instruction text (hidden) followed
///    by its result, both CFE_LINK | CFE_LINKPROTECTED.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline user32 {
namespace richedit {

/// The full CHARFORMAT2 state of a character.
struct CharFormat {
    u32 effects = 0;
    i32 height = 195;       ///< twips
    i32 offset = 0;         ///< twips, > 0 superscript
    u32 color = 0;          ///< COLORREF (CFE_AUTOCOLOR: the system window text)
    u8 charset = 0;
    u8 pitch = 0;
    std::u16string face = u"Segoe UI";
    u16 weight = 400;
    i16 spacing = 0;
    u32 back = 0;           ///< COLORREF (CFE_AUTOBACKCOLOR: the control's background)
    u32 lcid = 0x0409;
    u32 cookie = 0;
    i16 style = 0;
    u16 kerning = 0;
    u8 underline_type = 1;  ///< CFU_UNDERLINE
    u8 animation = 0;
    u8 rev_author = 0;
    u8 underline_color = 0;
    bool operator==(const CharFormat&) const = default;
};

/// The full PARAFORMAT2 state of a paragraph.
struct ParaFormat {
    u16 numbering = 0;
    u16 effects = 0;         ///< PFE_*
    i32 start_indent = 0;    ///< twips, first line
    i32 right_indent = 0;
    i32 offset = 0;          ///< second and later lines relative to the first
    u16 alignment = 1;       ///< PFA_LEFT
    std::vector<i32> tabs;   ///< rgxTabs (position | alignment << 24 | leader << 28)
    i32 space_before = 0;
    i32 space_after = 0;
    i32 line_spacing = 0;
    i16 style = -1;
    u8 line_spacing_rule = 0;
    u8 outline_level = 1;
    u16 shading_weight = 0;
    u16 shading_style = 0;
    u16 numbering_start = 0;
    u16 numbering_style = 0;
    u16 numbering_tab = 0;
    u16 border_space = 0;
    u16 border_width = 0;
    u16 borders = 0;
    bool operator==(const ParaFormat&) const = default;
};

[[nodiscard]] CharFormat default_char_format();
[[nodiscard]] ParaFormat default_para_format();

/// Apply the members @p mask (CFM_*) selects of @p src to @p dst
/// (EM_SETCHARFORMAT). CFE_LINKPROTECTED is not changeable.
void apply_char_format(CharFormat& dst, const CharFormat& src, u32 mask);
/// Apply the members @p mask (PFM_*) selects of @p src to @p dst
/// (EM_SETPARAFORMAT; PFM_OFFSETINDENT adds to the start indent).
void apply_para_format(ParaFormat& dst, const ParaFormat& src, u32 mask);
/// The CFM_* bits whose values agree between @p a and @p b.
[[nodiscard]] u32 char_format_agreement(const CharFormat& a, const CharFormat& b);
/// The PFM_* bits whose values agree between @p a and @p b.
[[nodiscard]] u32 para_format_agreement(const ParaFormat& a, const ParaFormat& b);

/// Rich text to insert: one format per character; @p paras has one
/// paragraph format per CR in @p text, and @p tail the format the text after
/// the last CR was read with (it applies when the fragment replaces the
/// whole document and so ends at the final mark).
struct Fragment {
    std::u16string text;
    std::vector<CharFormat> cf;
    std::vector<ParaFormat> paras;
    std::optional<ParaFormat> tail;
};

/// Plain text as a fragment of one format (CRLF / LF / CR become CR).
[[nodiscard]] Fragment plain_fragment(std::u16string_view text, const CharFormat& cf, const ParaFormat& pf,
                                      bool fold_line_ends = true);

class Document {
public:
    Document();
    /// Rich Edit 1.0 storage (the RICHEDIT class; richedit_classes_probe):
    /// text is kept as given -- CRLF, a lone LF and a lone CR each end a
    /// paragraph, CRLF counting two characters.
    void set_version1(bool v) { m_v1 = v; }
    [[nodiscard]] bool version1() const { return m_v1; }
    /// Whether @p cp ends a paragraph (CR, or in 1.0 storage LF / a CR not
    /// followed by LF).
    [[nodiscard]] bool is_para_end(i32 cp) const;
    /// Characters excluding the final paragraph mark.
    [[nodiscard]] i32 length() const { return static_cast<i32>(m_text.size()) - 1; }
    /// The text including the final mark.
    [[nodiscard]] const std::u16string& text() const { return m_text; }
    [[nodiscard]] char16_t at(i32 cp) const { return m_text[static_cast<usize>(cp)]; }
    [[nodiscard]] const CharFormat& char_format(i32 cp) const { return m_cf_table[m_cf[static_cast<usize>(cp)]]; }
    [[nodiscard]] u32 char_format_index(i32 cp) const { return m_cf[static_cast<usize>(cp)]; }
    [[nodiscard]] const CharFormat& format_by_index(u32 i) const { return m_cf_table[i]; }
    [[nodiscard]] usize format_count() const { return m_cf_table.size(); }
    /// The format of the paragraph containing @p cp (stored on its mark).
    [[nodiscard]] const ParaFormat& para_format(i32 cp) const;
    [[nodiscard]] i32 paragraph_start(i32 cp) const;
    /// The paragraph mark that ends the paragraph containing @p cp.
    [[nodiscard]] i32 paragraph_end(i32 cp) const;

    /// Replace [@p a, @p b) by @p f; returns the end of the inserted text.
    /// @p whole: the fragment replaces the whole document (its tail format
    /// goes onto the final mark).
    i32 replace(i32 a, i32 b, const Fragment& f, bool whole = false);
    /// Copy [@p a, @p b) as a fragment.
    [[nodiscard]] Fragment slice(i32 a, i32 b) const;
    void clear(const CharFormat& cf, const ParaFormat& pf);
    void set_char_format(i32 a, i32 b, const CharFormat& src, u32 mask);
    /// Every character's format replaced through @p f.
    template <class F>
    void map_formats(F&& f) {
        for (auto& c : m_cf_table) f(c);
        compact();
    }
    void set_char_effect(i32 a, i32 b, u32 effect, bool on);
    void set_para_format(i32 a, i32 b, const ParaFormat& src, u32 mask);
    /// The final mark's character format (the format of an empty document).
    void set_final_format(const CharFormat& cf);

private:
    u32 intern(const CharFormat& cf);
    u32 intern(const ParaFormat& pf);
    void compact();
    std::u16string m_text;          ///< always ends with '\r'
    std::vector<u32> m_cf;          ///< per character
    std::vector<u32> m_pf;          ///< per character; meaningful on CRs
    std::vector<CharFormat> m_cf_table;
    std::vector<ParaFormat> m_pf_table;
    bool m_v1 = false;
};

// ---- RTF ---------------------------------------------------------------------

struct RtfReadResult {
    bool ok = false;
    i32 error = 0;          ///< EDITSTREAM::dwError when !ok (measured: -16 for non-RTF)
    /// Recognised-but-not-modelled RTF features, for the caller's one-time
    /// UNIMPLEMENTED log (pictures, objects, tables, Word lists, ...).
    std::vector<std::string> unsupported;
};

/// Parse RTF @p bytes into @p out. @p base / @p base_pf: the format the
/// stream starts with (\plain resets to @p plain). @p utf8: SF_USECODEPAGE
/// with CP_UTF8 (the \'hh bytes and plain text are UTF-8). @p whole: the
/// stream replaces the document, so its last \par merges with the final mark.
RtfReadResult read_rtf(std::string_view bytes, const CharFormat& plain, const ParaFormat& base_pf, bool whole,
                       u32 code_page, Fragment& out, bool crlf_paragraphs = false);
[[nodiscard]] bool looks_like_rtf(std::string_view bytes);

struct RtfWriteOptions {
    u32 code_page = 1252;
    u32 os_build = 0;       ///< \*\generator Riched20 10.0.<build>
    u32 lcid = 0x0409;
    bool utf8 = false;      ///< SF_USECODEPAGE CP_UTF8
};
/// EM_STREAMOUT SF_RTF of [@p a, @p b) (the final mark is written as \par
/// when @p b reaches it), in the layout Windows writes (measured: header,
/// font and colour tables, generator group, \pard\par per paragraph).
[[nodiscard]] std::string write_rtf(const Document& doc, i32 a, i32 b, const RtfWriteOptions& opt);

// ---- Text queries --------------------------------------------------------------

/// URL detection settings (EM_AUTOURLDETECT).
struct UrlDetect {
    u32 flags = 0;
    std::vector<std::u16string> schemes;   ///< empty: Learn's default list
};
/// Mark detected links CFE_LINK and remove CFE_LINK from unprotected text
/// that no longer matches (Learn EM_AUTOURLDETECT remarks). Returns whether
/// any format changed.
bool detect_links(Document& doc, const UrlDetect& d);
/// The extent of the CFE_LINK run containing @p cp; nullopt when @p cp is
/// not link text.
[[nodiscard]] std::optional<std::pair<i32, i32>> link_range(const Document& doc, i32 cp);

/// EM_FINDTEXT*: the match [start, end) or nullopt. @p down: search forward
/// from @p from to @p to (-1: the end); otherwise backward from @p from
/// down to @p to.
[[nodiscard]] std::optional<std::pair<i32, i32>> find_text(const Document& doc, i32 from, i32 to,
                                                           std::u16string_view what, bool down,
                                                           bool match_case, bool whole_word);

/// Word-break classes (EM_FINDWORDBREAK WB_CLASSIFY: class | WBF_* flags).
[[nodiscard]] u32 classify(char16_t c);
[[nodiscard]] bool is_delimiter(char16_t c);
/// EM_FINDWORDBREAK for @p code at @p cp.
[[nodiscard]] i32 word_break(const Document& doc, u32 code, i32 cp);
/// The word containing @p cp (double-click selection).
[[nodiscard]] std::pair<i32, i32> word_at(const Document& doc, i32 cp);

/// Text of [@p a, @p b): @p crlf turns CR and VT into CRLF; @p no_hidden
/// drops CFE_HIDDEN text.
[[nodiscard]] std::u16string text_of(const Document& doc, i32 a, i32 b, bool crlf, bool no_hidden);

/// The paper-independent conversions (96 DPI screen, Learn: twips are
/// 1/1440 inch).
[[nodiscard]] inline i32 twips_to_px(i32 twips, i32 dpi = 96) {
    const i64 v = static_cast<i64>(twips) * dpi;
    return static_cast<i32>(v >= 0 ? (v + 720) / 1440 : -((-v + 720) / 1440));
}

} // namespace richedit
} // namespace vitreo::winapi::user32
