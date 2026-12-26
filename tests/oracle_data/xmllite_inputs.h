/* XmlLite probe corpus, shared by tools/oracle_probe/xmllite_probe.c (run on
 * Windows; output recorded as xmllite_probe{32,64}.expected) and the Vitreo
 * test that replays it through the host engine. C11 and C++20 both compile
 * it. Edit only together with a re-recording on Windows. */
#ifndef VITREO_XMLLITE_INPUTS_H
#define VITREO_XMLLITE_INPUTS_H

#ifdef __cplusplus
typedef char16_t xl_char;
#else
#include <uchar.h>
typedef char16_t xl_char;
#endif

/* ---------------------------------------------------------------- reader */

/* Reader case flags. */
#define XLR_DTD_PARSE   0x01u /* XmlReaderProperty_DtdProcessing = Parse */
#define XLR_FRAGMENT    0x02u /* ConformanceLevel = Fragment */
#define XLR_DOCUMENT    0x04u /* ConformanceLevel = Document */
#define XLR_MAXDEPTH2   0x08u /* MaxElementDepth = 2 */
#define XLR_CHUNKS      0x10u /* ReadValueChunk(3) on value nodes */
#define XLR_BYNAME      0x20u /* MoveToAttributeByName probes on elements */
#define XLR_INPUT_CP    0x40u /* CreateXmlReaderInputWithEncodingCodePage */
#define XLR_INPUT_NAME  0x80u /* CreateXmlReaderInputWithEncodingName */
#define XLR_HINT        0x100u /* fEncodingHint = TRUE */
#define XLR_MAXENT1     0x200u /* MaxEntityExpansion = 1 */

struct xl_reader_case {
    const char* name;
    const char* bytes;
    unsigned len; /* 0 = strlen(bytes) */
    unsigned flags;
    unsigned codepage;
    const xl_char* encoding_name;
};

#define XLR(n, s, f) {n, s, sizeof(s) - 1, f, 0, 0}

static const struct xl_reader_case xl_reader_cases[] = {
    XLR("decl_empty", "<?xml version=\"1.0\"?><a/>", 0),
    XLR("decl_full", "<?xml version=\"1.0\" encoding=\"utf-8\" standalone=\"yes\"?>\r\n<root a=\"1\" b='2'>\n  text &amp; &lt;&gt;&quot;&apos;&#65;&#x42;<![CDATA[cd<>&]]><!-- c --><?pi  data ?><e/></root>\n", XLR_BYNAME),
    XLR("no_decl", "<a>x</a>", 0),
    XLR("leading_ws", "  \n<a>  </a>  ", 0),
    XLR("ws_between", "<a>\n  <b> t </b>\n  <c/>\n</a>", 0),
    XLR("crlf", "<a b=\"x\r\ny\tz\">l1\r\nl2\rl3\n</a>", 0),
    XLR("attr_norm", "<a b=\" &#9; &#10; &#13; x \" c=\"&lt;&#x20;\"/>", 0),
    XLR("ns", "<p:a xmlns:p=\"urn:p\" xmlns=\"urn:d\" p:x=\"1\" y=\"2\"><b/><p:c xmlns:p=\"urn:q\" p:z=\"3\"/><d xmlns=\"\"/></p:a>", XLR_BYNAME),
    XLR("xml_prefix", "<a xml:lang=\"en\" xml:space=\"preserve\"> </a>", 0),
    XLR("pi_comment", "<?target?><!--x--><a><?t2 v?><!----></a><!-- tail -->", 0),
    XLR("cdata_only", "<a><![CDATA[]]><![CDATA[x]]]]></a>", 0),
    XLR("char_refs", "<a>&#x10000;&#1114111;&#x7f;</a>", 0),
    XLR("dtd_prohibit", "<!DOCTYPE r [<!ENTITY e \"val\">]><r>&e;</r>", 0),
    XLR("dtd_parse", "<!DOCTYPE r [<!ENTITY e \"val\"><!ATTLIST r d CDATA \"def\" f CDATA #IMPLIED><!ELEMENT r ANY>]><r>&e;</r>", XLR_DTD_PARSE),
    XLR("dtd_system", "<!DOCTYPE r SYSTEM \"r.dtd\"><r/>", XLR_DTD_PARSE),
    XLR("dtd_public", "<!DOCTYPE r PUBLIC \"-//X//Y\" \"r.dtd\"><r/>", XLR_DTD_PARSE),
    XLR("dtd_entity_nested", "<!DOCTYPE r [<!ENTITY a \"1&b;2\"><!ENTITY b \"<i>x</i>\">]><r>&a;</r>", XLR_DTD_PARSE),
    XLR("dtd_entity_recursive", "<!DOCTYPE r [<!ENTITY a \"&b;\"><!ENTITY b \"&a;\">]><r>&a;</r>", XLR_DTD_PARSE),
    XLR("dtd_entity_attr", "<!DOCTYPE r [<!ENTITY e \"v\">]><r x=\"a&e;b\"/>", XLR_DTD_PARSE),
    XLR("dtd_maxent", "<!DOCTYPE r [<!ENTITY e \"v\">]><r>&e;&e;</r>", XLR_DTD_PARSE | XLR_MAXENT1),
    XLR("err_unclosed", "<a>", 0),
    XLR("err_mismatch", "<a></b>", 0),
    XLR("err_dupattr", "<a x=\"1\" x=\"2\"/>", 0),
    XLR("err_undef_entity", "<a>&undef;</a>", 0),
    XLR("err_unquoted", "<a b=1/>", 0),
    XLR("err_lt_eof", "<a><", 0),
    XLR("err_empty", "", 0),
    XLR("err_ws_only", "  ", 0),
    XLR("err_text_root", "text", 0),
    XLR("err_two_roots", "<a/><b/>", 0),
    XLR("err_decl_late", " <?xml version=\"1.0\"?><a/>", 0),
    XLR("err_decl_twice", "<?xml version=\"1.0\"?><?xml version=\"1.0\"?><a/>", 0),
    XLR("err_cdend", "<a>]]></a>", 0),
    XLR("err_badname", "<1a/>", 0),
    XLR("err_qname", "<a:b:c/>", 0),
    XLR("err_undeclared_prefix", "<p:a/>", 0),
    XLR("err_empty_ns_prefix", "<a xmlns:p=\"\"/>", 0),
    XLR("err_charref_zero", "<a>&#0;</a>", 0),
    XLR("err_charref_hex", "<a>&#xZ;</a>", 0),
    XLR("err_charref_dec", "<a>&#1a;</a>", 0),
    XLR("err_charref_big", "<a>&#x110000;</a>", 0),
    XLR("err_comment_dash", "<a><!-- a -- b --></a>", 0),
    XLR("err_ctrl_char", "<a>\x01</a>", 0),
    XLR("err_xml_space", "<a xml:space=\"bad\"/>", 0),
    XLR("err_lt_in_attr", "<a b=\"<\"/>", 0),
    XLR("err_pi_xml", "<a><?xml x?></a>", 0),
    XLR("err_no_eq", "<a b \"1\"/>", 0),
    XLR("err_decl_version", "<?xml encoding=\"utf-8\"?><a/>", 0),
    XLR("err_decl_standalone", "<?xml version=\"1.0\" standalone=\"maybe\"?><a/>", 0),
    XLR("err_xmlns_prefix", "<a xmlns:xmlns=\"urn:x\"/>", 0),
    XLR("err_xml_prefix_uri", "<a xmlns:xml=\"urn:x\"/>", 0),
    XLR("err_line_pos", "<a>\n  <b>\n    <c x='1' x='2'/>\n  </b>\n</a>", 0),
    XLR("err_end_tag_space", "<a></a >x", 0),
    XLR("err_amp_alone", "<a>a & b</a>", 0),
    XLR("err_doc_after_root", "<a/>text", 0),
    XLR("frag_text", "text<a/><b>x</b>tail", XLR_FRAGMENT),
    XLR("frag_decl", "<?xml version=\"1.0\"?><a/><b/>", XLR_FRAGMENT),
    XLR("doc_level", "<a/><b/>", XLR_DOCUMENT),
    XLR("maxdepth", "<a><b><c/></b></a>", XLR_MAXDEPTH2),
    XLR("maxent_many", "<!DOCTYPE r [<!ENTITY e \"v\">]><r>&e;&e;&e;&e;&e;&e;&e;&e;&e;&e;</r>", XLR_DTD_PARSE | XLR_MAXENT1),
    XLR("maxent_nested", "<!DOCTYPE r [<!ENTITY a \"&b;&b;\"><!ENTITY b \"x\">]><r>&a;</r>", XLR_DTD_PARSE | XLR_MAXENT1),
    XLR("lazy_text_err", "<a>ab&undef;</a>", 0),
    XLR("ws_then_badref", "<a> &undef;</a>", 0),
    XLR("ws_then_text", "<a> \n x</a>", 0),
    XLR("chunks_ws", "<a>  <b/>\n</a>", XLR_CHUNKS),
    XLR("chunks", "<a x=\"attrvalue\">some text here<!--comment!--></a>", XLR_CHUNKS),
    XLR("enc_utf8_bom", "\xEF\xBB\xBF<a>\xC3\xA9</a>", 0),
    XLR("enc_utf16le_bom", "\xFF\xFE<\0a\0>\0\xE9\0<\0/\0a\0>\0", 0),
    XLR("enc_utf16be_bom", "\xFE\xFF\0<\0a\0>\0\xE9\0<\0/\0a\0>", 0),
    XLR("enc_utf16le_nobom", "<\0a\0>\0x\0<\0/\0a\0>\0", 0),
    XLR("enc_latin1", "<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a>\xE9\xFF</a>", 0),
    XLR("enc_1252", "<?xml version=\"1.0\" encoding=\"windows-1252\"?><a>\x80\x9F</a>", 0),
    XLR("enc_unknown", "<?xml version=\"1.0\" encoding=\"x-unknown-enc\"?><a/>", 0),
    XLR("enc_utf16_label_utf8", "<?xml version=\"1.0\" encoding=\"utf-16\"?><a/>", 0),
    XLR("enc_bad_utf8", "<a>\xC3\x28</a>", 0),
    XLR("enc_ascii", "<?xml version=\"1.0\" encoding=\"us-ascii\"?><a>z</a>", 0),
    XLR("enc_badname", "<?xml version=\"1.0\" encoding=\"1bad\"?><a/>", 0),
    XLR("enc_utf16bom_decl_utf8", "\xFF\xFE<\0?\0x\0m\0l\0 \0v\0e\0r\0s\0i\0o\0n\0=\0'\0\x31\0.\0\x30\0'\0 \0e\0n\0c\0o\0d\0i\0n\0g\0=\0'\0u\0t\0f\0-\0\x38\0'\0?\0>\0<\0a\0/\0>\0", 0),
    XLR("enc_utf16bom_decl_utf16", "\xFF\xFE<\0?\0x\0m\0l\0 \0v\0e\0r\0s\0i\0o\0n\0=\0'\0\x31\0.\0\x30\0'\0 \0e\0n\0c\0o\0d\0i\0n\0g\0=\0'\0U\0C\0S\0-\0\x32\0'\0?\0>\0<\0a\0/\0>\0", 0),
    XLR("enc_utf8bom_decl_1252", "\xEF\xBB\xBF<?xml version='1.0' encoding='windows-1252'?><a>\xE9</a>", 0),
    XLR("enc_utf8bom_decl_ascii", "\xEF\xBB\xBF<?xml version='1.0' encoding='us-ascii'?><a>z</a>", 0),
    XLR("enc_ucs4le", "<\0\0\0a\0\0\0/\0\0\0>\0\0\0", 0),
    XLR("enc_truncated_utf8", "<a>\xE2\x82", 0),
    XLR("enc_utf16_odd", "\xFF\xFE<\0a\0/\0>", 0),
    {"auto_text", "text<a/>", 0, XLR_FRAGMENT | XLR_DOCUMENT, 0, 0},
    {"auto_two", "<a/><b/>", 0, XLR_FRAGMENT | XLR_DOCUMENT, 0, 0},
    {"auto_decl_text", "<?xml version=\"1.0\"?>x<a/>", 0, XLR_FRAGMENT | XLR_DOCUMENT, 0, 0},
    XLR("ws_before_text_top", " x<a/>", 0),
    XLR("cdata_top", "<![CDATA[x]]><a/>", 0),
    XLR("end_top", "</a>", 0),
    XLR("pi_xml_upper", "<?XML x?><a/>", 0),
    XLR("pi_colon", "<?a:b x?><a/>", 0),
    XLR("pi_nows", "<?pi?><?pi\tv ?><a/>", 0),
    XLR("attr_nows", "<a x='1'y='2'/>", 0),
    XLR("lt_name_space", "< a/>", 0),
    XLR("colon_start", "<:a/>", 0),
    XLR("colon_end", "<a:/>", 0),
    XLR("unclosed_attr", "<a x='1", 0),
    XLR("end_tag_noclose", "<a></a", 0),
    XLR("bad_end_start", "<a><b></a></b>", 0),
    XLR("xmlns_xml_ok", "<a xmlns:xml='http://www.w3.org/XML/1998/namespace'/>", 0),
    XLR("xmlns_uri_reserved", "<a xmlns:q='http://www.w3.org/XML/1998/namespace'/>", 0),
    XLR("xmlns_ns_reserved", "<a xmlns='http://www.w3.org/2000/xmlns/'/>", 0),
    XLR("dup_expanded", "<a xmlns:p='u' xmlns:q='u' p:x='1' q:x='2'/>", 0),
    XLR("decl_single_quotes", "<?xml version='1.0' encoding='UTF-8' standalone='no' ?><a/>", 0),
    XLR("decl_bad_version", "<?xml version=\"2.0\"?><a/>", 0),
    XLR("decl_noquote", "<?xml version=1.0?><a/>", 0),
    XLR("decl_order", "<?xml version=\"1.0\" standalone=\"yes\" encoding=\"utf-8\"?><a/>", 0),
    XLR("decl_noclose", "<?xml version=\"1.0\" ><a/>", 0),
    XLR("surrogates", "<a>\xF0\x9F\x98\x80</a>", 0),
    XLR("char_fffe", "<a>\xEF\xBF\xBE</a>", 0),
    XLR("cdata_bad", "<a><![CDATA[x</a>", 0),
    XLR("cdata_typo", "<a><![CDATX[x]]></a>", 0),
    XLR("comment_end_dash", "<a><!-- x ---></a>", 0),
    XLR("comment_unclosed", "<a><!-- x", 0),
    XLR("bang_other", "<a><!x></a>", 0),
    XLR("entref_noname", "<a>&;</a>", 0),
    XLR("entref_nosemi", "<a>&lt</a>", 0),
    XLR("charref_nosemi", "<a>&#65</a>", 0),
    XLR("charref_empty", "<a>&#;</a>", 0),
    XLR("charref_surrogate", "<a>&#xD800;</a>", 0),
    XLR("attr_charref_lt", "<a x='&#60;&lt;'/>", 0),
    XLR("attr_amp_bad", "<a x='a&b'/>", 0),
    {"input_cp0", "<a>\xC3\xA9</a>", 0, XLR_INPUT_CP, 0, 0},
    {"input_cp1200_ascii", "<a/>", 0, XLR_INPUT_CP, 1200, 0},
    {"input_cp1252", "<a>\x80\xE9</a>", 0, XLR_INPUT_CP, 1252, 0},
    {"input_cp1252_hint", "<?xml version=\"1.0\" encoding=\"utf-8\"?><a>\xC3\xA9</a>", 0, XLR_INPUT_CP | XLR_HINT, 1252, 0},
    {"input_cp1252_nohint_decl", "<?xml version=\"1.0\" encoding=\"utf-8\"?><a>\xE9</a>", 0, XLR_INPUT_CP, 1252, 0},
    {"input_name_latin1", "<a>\xE9</a>", 0, XLR_INPUT_NAME, 0, u"iso-8859-1"},
    {"input_name_bad", "<a/>", 0, XLR_INPUT_NAME, 0, u"no-such-encoding"},
    {"input_cp_utf16", "<\0a\0/\0>\0", 8, XLR_INPUT_CP, 1200, 0},
};

#define XL_READER_CASE_COUNT (sizeof(xl_reader_cases) / sizeof(xl_reader_cases[0]))

/* ---------------------------------------------------------------- writer */

enum xl_writer_op {
    XW_SCENARIO = 1,  /* s1 = name; a = output kind (XWO_*), b = codepage, s2 = encoding name */
    XW_PROP,          /* a = property, b = value */
    XW_GETPROP,       /* a = property */
    XW_OUTPUT,        /* SetOutput again with the scenario's output */
    XW_OUTPUT_NULL,   /* SetOutput(NULL) */
    XW_ATTRS_FROM_READER, /* s1 = UTF-16 xml; reader on first element; WriteAttributes(b) */
    XW_ATTR,          /* s1 prefix, s2 local, s3 ns, s4 value */
    XW_CDATA,         /* s1 */
    XW_CHARENT,       /* a */
    XW_CHARS,         /* s1, a = count (~0u = NULL pointer) */
    XW_COMMENT,       /* s1 */
    XW_DOCTYPE,       /* s1 name, s2 pub, s3 sys, s4 subset */
    XW_ELSTRING,      /* s1 prefix, s2 local, s3 ns, s4 value */
    XW_ENDDOC,
    XW_ENDEL,
    XW_ENTREF,        /* s1 */
    XW_FULLEND,
    XW_NAME,          /* s1 */
    XW_NMTOKEN,       /* s1 */
    XW_NODE_FROM_READER,  /* s1 = UTF-16 xml; WriteNode for every node until EOF, b = default attrs */
    XW_SHALLOW_FROM_READER, /* s1 = UTF-16 xml; WriteNodeShallow for every node, b = default attrs */
    XW_PI,            /* s1 name, s2 text */
    XW_QNAME,         /* s1 local, s2 ns */
    XW_RAW,           /* s1 */
    XW_RAWCHARS,      /* s1, a = count */
    XW_STARTDOC,      /* a = standalone */
    XW_STARTEL,       /* s1 prefix, s2 local, s3 ns */
    XW_STRING,        /* s1 */
    XW_SURROGATE,     /* a = low, b = high */
    XW_WS,            /* s1 */
    XW_FLUSH,
    XW_END            /* end of table */
};

/* Output kinds. */
#define XWO_STREAM 0   /* the stream itself */
#define XWO_CP     1   /* CreateXmlWriterOutputWithEncodingCodePage(b) */
#define XWO_NAME   2   /* CreateXmlWriterOutputWithEncodingName(s2) */
#define XWO_NONE   3   /* no SetOutput at all */

struct xl_writer_op_row {
    int op;
    unsigned a;
    unsigned b;
    const xl_char* s1;
    const xl_char* s2;
    const xl_char* s3;
    const xl_char* s4;
};

#define XW0(op) {op, 0, 0, 0, 0, 0, 0}
#define XWS(n) {XW_SCENARIO, XWO_STREAM, 0, u##n, 0, 0, 0}
#define XWP(p, v) {XW_PROP, p, v, 0, 0, 0, 0}
#define XWSTART(p, l, n) {XW_STARTEL, 0, 0, p, l, n, 0}
#define XWATTR(p, l, n, v) {XW_ATTR, 0, 0, p, l, n, v}
#define XWSTR(s) {XW_STRING, 0, 0, s, 0, 0, 0}
#define XWEL(p, l, n, v) {XW_ELSTRING, 0, 0, p, l, n, v}

/* Property numbers (xmllite.h XmlWriterProperty). */
#define XWP_MULTILANG 0
#define XWP_INDENT 1
#define XWP_BOM 2
#define XWP_OMITDECL 3
#define XWP_CONFORMANCE 4
#define XWP_COMPACT 5

static const struct xl_writer_op_row xl_writer_ops[] = {
    XWS("defaults"),
    {XW_GETPROP, 0, 0, 0, 0, 0, 0}, {XW_GETPROP, 1, 0, 0, 0, 0, 0}, {XW_GETPROP, 2, 0, 0, 0, 0, 0},
    {XW_GETPROP, 3, 0, 0, 0, 0, 0}, {XW_GETPROP, 4, 0, 0, 0, 0, 0}, {XW_GETPROP, 5, 0, 0, 0, 0, 0},
    {XW_GETPROP, 6, 0, 0, 0, 0, 0},
    {XW_PROP, 6, 1, 0, 0, 0, 0}, {XW_PROP, XWP_INDENT, 2, 0, 0, 0, 0}, {XW_GETPROP, XWP_INDENT, 0, 0, 0, 0, 0},
    {XW_PROP, XWP_CONFORMANCE, 3, 0, 0, 0, 0}, {XW_GETPROP, XWP_CONFORMANCE, 0, 0, 0, 0, 0},
    XW0(XW_FLUSH),

    XWS("simple"),
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWSTART(0, u"root", 0),
    XWATTR(0, u"a", 0, u"v<>&\"'\t\n\r"),
    XWSTR(u"t<>&\"'\t\n\r]]>"),
    {XW_CDATA, 0, 0, u"c]]>d", 0, 0, 0},
    {XW_COMMENT, 0, 0, u"c--d-", 0, 0, 0},
    {XW_PI, 0, 0, u"tgt", u"some ?> data", 0, 0},
    {XW_CHARENT, 0x41, 0, 0, 0, 0, 0},
    {XW_CHARENT, 0xE9, 0, 0, 0, 0, 0},
    {XW_CHARS, 3, 0, u"abcdef", 0, 0, 0},
    {XW_RAW, 0, 0, u"<raw/>&", 0, 0, 0},
    {XW_RAWCHARS, 2, 0, u"xyz", 0, 0, 0},
    XWEL(0, u"child", 0, u"val"),
    XWEL(0, u"empty", 0, 0),
    XWSTART(0, u"e2", 0), XW0(XW_ENDEL),
    XWSTART(0, u"e3", 0), XW0(XW_FULLEND),
    {XW_ENTREF, 0, 0, u"amp", 0, 0, 0},
    {XW_NAME, 0, 0, u"a:b", 0, 0, 0},
    {XW_NMTOKEN, 0, 0, u"-x.1", 0, 0, 0},
    {XW_SURROGATE, 0xDC00, 0xD800, 0, 0, 0, 0},
    {XW_WS, 0, 0, u" \t\r\n", 0, 0, 0},
    XW0(XW_ENDEL),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("indent"),
    XWP(XWP_INDENT, 1),
    {XW_STARTDOC, 1, 0, 0, 0, 0, 0},
    {XW_COMMENT, 0, 0, u"top", 0, 0, 0},
    XWSTART(0, u"r", 0),
    XWATTR(0, u"a", 0, u"1"),
    XWSTART(0, u"b", 0),
    XWEL(0, u"c", 0, u"x"),
    XWEL(0, u"d", 0, 0),
    {XW_COMMENT, 0, 0, u"in", 0, 0, 0},
    {XW_PI, 0, 0, u"p", 0, 0, 0},
    XW0(XW_ENDEL),
    XWSTART(0, u"m", 0), XWSTR(u"mixed"), XWSTART(0, u"i", 0), XW0(XW_ENDEL), XW0(XW_ENDEL),
    XWSTART(0, u"f", 0), XW0(XW_FULLEND),
    {XW_CDATA, 0, 0, u"cd", 0, 0, 0},
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("indent_ws"),
    XWP(XWP_INDENT, 1),
    XWSTART(0, u"r", 0), {XW_WS, 0, 0, u"\n", 0, 0, 0}, XWSTART(0, u"b", 0), XW0(XW_ENDEL), XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("omit_decl_no_bom"),
    XWP(XWP_OMITDECL, 1),
    XWP(XWP_BOM, 0),
    {XW_STARTDOC, 2, 0, 0, 0, 0, 0},
    XWSTART(0, u"a", 0), XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("no_compact"),
    XWP(XWP_COMPACT, 0),
    XWSTART(0, u"a", 0), XWSTART(0, u"b", 0), XW0(XW_ENDEL), XWEL(0, u"c", 0, 0), XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("namespaces"),
    XWSTART(u"p", u"a", u"urn:p"),
    XWATTR(u"xmlns", u"q", 0, u"urn:q"),
    XWATTR(u"q", u"x", u"urn:q", u"1"),
    XWATTR(0, u"y", u"urn:r", u"2"),
    XWATTR(u"p", u"z", 0, u"3"),
    XWSTART(0, u"b", u"urn:d"),
    XWSTART(0, u"c", 0),
    XWEL(u"p", u"e", 0, u"v"),
    XWEL(0, u"f", u"urn:p", 0),
    XWSTART(u"p", u"g", u"urn:other"),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("ns_default_attr"),
    XWSTART(0, u"a", 0),
    XWATTR(0, u"xmlns", 0, u"urn:d"),
    XWATTR(u"xml", u"lang", 0, u"en"),
    XWATTR(u"xml", u"space", 0, u"preserve"),
    XWSTART(0, u"b", u"urn:d"),
    {XW_QNAME, 0, 0, u"q", u"urn:d", 0, 0},
    XW0(XW_ENDEL), XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("errors_ns"),
    XWSTART(u"p", u"a", 0),
    XWSTART(u"p", u"a", u"urn:p"),
    XWATTR(u"p", u"x", u"urn:other", u"1"),
    XWATTR(u"xmlns", u"xmlns", 0, u"urn:x"),
    XWATTR(u"xmlns", u"xml", 0, u"urn:x"),
    XWATTR(u"xmlns", u"q", 0, u"http://www.w3.org/XML/1998/namespace"),
    XWATTR(u"xmlns", u"q", 0, u"http://www.w3.org/2000/xmlns/"),
    XWATTR(0, u"d", 0, u"1"),
    XWATTR(0, u"d", 0, u"2"),
    XWATTR(u"xml", u"space", 0, u"bad"),
    {XW_QNAME, 0, 0, u"q", u"urn:undeclared", 0, 0},
    XW0(XW_FLUSH),

    XWS("errors_sequence"),
    XW0(XW_ENDEL),
    XWSTART(0, u"a", 0),
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWSTR(u"x"),
    XWATTR(0, u"late", 0, u"1"),
    {XW_WS, 0, 0, u"x", 0, 0, 0},
    {XW_SURROGATE, 0x41, 0x42, 0, 0, 0, 0},
    {XW_CHARENT, 0xD800, 0, 0, 0, 0, 0},
    {XW_CHARS, ~0u, 0, 0, 0, 0, 0},
    XWSTR(u"\xD800"),
    {XW_COMMENT, 0, 0, 0, 0, 0, 0},
    {XW_PI, 0, 0, u"xml", u"x", 0, 0},
    {XW_PI, 0, 0, u"1bad", u"x", 0, 0},
    XWSTART(0, u"1bad", 0),
    XWSTART(0, 0, 0),
    {XW_NAME, 0, 0, u"bad name", 0, 0, 0},
    {XW_NMTOKEN, 0, 0, u"a b", 0, 0, 0},
    {XW_ENTREF, 0, 0, u"1x", 0, 0, 0},
    {XW_DOCTYPE, 0, 0, u"late", 0, 0, 0},
    XW0(XW_ENDEL), XW0(XW_ENDEL),
    XWSTR(u"after"),
    XW0(XW_ENDDOC),
    XWSTART(0, u"again", 0),
    XW0(XW_FLUSH),

    XWS("doctype"),
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    {XW_DOCTYPE, 0, 0, u"r", u"-//P//Q", u"r.dtd", u"<!ENTITY e \"v\">"},
    {XW_DOCTYPE, 0, 0, u"r", 0, 0, 0},
    XWSTART(0, u"r", 0),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("doctype_variants"),
    {XW_DOCTYPE, 0, 0, u"r", 0, u"s.dtd", 0},
    XW0(XW_FLUSH),
    XWS("doctype_pub_only"),
    {XW_DOCTYPE, 0, 0, u"r", u"-//P", 0, 0},
    {XW_DOCTYPE, 0, 0, 0, 0, 0, 0},
    XW0(XW_FLUSH),
    XWS("doctype_bad"),
    {XW_DOCTYPE, 0, 0, u"r", u"bad\"pub", u"s'\"", 0},
    {XW_DOCTYPE, 0, 0, u"1r", 0, 0, 0},
    XW0(XW_FLUSH),

    XWS("fragment"),
    XWP(XWP_CONFORMANCE, 1),
    XWSTR(u"text"),
    XWSTART(0, u"a", 0), XW0(XW_ENDEL),
    XWSTART(0, u"b", 0), XW0(XW_ENDEL),
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XW0(XW_FLUSH),

    XWS("document_level"),
    XWP(XWP_CONFORMANCE, 2),
    XWSTR(u"text"),
    XWSTART(0, u"a", 0), XW0(XW_ENDEL),
    XWSTART(0, u"b", 0), XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("auto_two_roots"),
    XWSTART(0, u"a", 0), XW0(XW_ENDEL),
    XWSTART(0, u"b", 0), XW0(XW_ENDEL),
    {XW_COMMENT, 0, 0, u"c", 0, 0, 0},
    XW0(XW_FLUSH),

    XWS("auto_startdoc_then_text"),
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWSTR(u"t"),
    {XW_WS, 0, 0, u" ", 0, 0, 0},
    XWSTART(0, u"a", 0),
    XW0(XW_FLUSH),

    XWS("enddoc_closes"),
    XWSTART(0, u"a", 0), XWSTART(0, u"b", 0), XWATTR(0, u"x", 0, u"1"), XWSTR(u"t"), XWSTART(0, u"c", 0),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("props_after_output"),
    XWSTART(0, u"a", 0),
    XWP(XWP_INDENT, 1),
    {XW_GETPROP, XWP_INDENT, 0, 0, 0, 0, 0},
    XW0(XW_OUTPUT),
    XWSTART(0, u"b", 0),
    XW0(XW_FLUSH),

    XWS("output_null"),
    XWSTART(0, u"a", 0),
    XW0(XW_OUTPUT_NULL),
    XWSTART(0, u"b", 0),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_NONE, 0, u"no_output", 0, 0, 0},
    XWSTART(0, u"a", 0),
    XW0(XW_ENDEL),
    XW0(XW_FLUSH),
    {XW_GETPROP, XWP_INDENT, 0, 0, 0, 0, 0},

    {XW_SCENARIO, XWO_NAME, 0, u"enc_utf16", u"utf-16", 0, 0},
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWEL(0, u"a", 0, u"\x00E9\xD83D\xDE00"),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_NAME, 0, u"enc_utf16_nobom", u"UTF-16", 0, 0},
    XWP(XWP_BOM, 0),
    XWEL(0, u"a", 0, u"x"),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_CP, 1252, u"enc_cp1252", 0, 0, 0},
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWSTART(0, u"a", 0),
    XWATTR(0, u"v", 0, u"\x00E9\x20AC\x4E2D"),
    XWSTR(u"\x00E9\x20AC\x4E2D"),
    {XW_CDATA, 0, 0, u"\x00E9\x4E2D", 0, 0, 0},
    {XW_COMMENT, 0, 0, u"\x4E2D", 0, 0, 0},
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_NAME, 0, u"enc_latin1", u"iso-8859-1", 0, 0},
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWEL(0, u"a", 0, u"\x00E9\x0100"),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_NAME, 0, u"enc_ascii", u"us-ascii", 0, 0},
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWEL(0, u"a", 0, u"\x00E9"),
    {XW_SURROGATE, 0xDE00, 0xD83D, 0, 0, 0, 0},
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_NAME, 0, u"enc_bad_name", u"no-such-enc", 0, 0},
    XWEL(0, u"a", 0, 0),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_CP, 1200, u"enc_cp1200", 0, 0, 0},
    XWEL(0, u"a", 0, 0),
    XW0(XW_FLUSH),

    {XW_SCENARIO, XWO_CP, 65001, u"enc_cp65001_decl", 0, 0, 0},
    {XW_STARTDOC, 0, 0, 0, 0, 0, 0},
    XWEL(0, u"a", 0, 0),
    XW0(XW_FLUSH),

    XWS("from_reader"),
    {XW_NODE_FROM_READER, 0, 0, u"<?xml version=\"1.0\"?><!--c--><r a=\"1\" xmlns:p=\"urn:p\"><p:b p:c=\"2\">t&amp;<![CDATA[x]]></p:b><?pi d?><e/>\n</r>", 0, 0, 0},
    XW0(XW_FLUSH),

    XWS("from_reader_shallow"),
    {XW_SHALLOW_FROM_READER, 0, 0, u"<r a=\"1\"><b>t</b><e/></r>", 0, 0, 0},
    XW0(XW_FLUSH),

    XWS("from_reader_attrs"),
    XWSTART(0, u"w", 0),
    {XW_ATTRS_FROM_READER, 0, 0, u"<r a=\"1\" b=\"&lt;\" xmlns:p=\"urn:p\" p:c=\"3\"/>", 0, 0, 0},
    XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("compact"),
    XWP(XWP_COMPACT, 1),
    XWSTART(0, u"a", 0), XWSTART(0, u"b", 0), XWATTR(0, u"x", 0, u"1"), XW0(XW_ENDEL), XWEL(0, u"c", 0, 0), XWEL(0, u"d", 0, u""), XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("auto_prefix"),
    XWSTART(0, u"a", u"urn:a"),
    XWATTR(0, u"x", u"urn:1", u"1"),
    XWATTR(0, u"y", u"urn:2", u"2"),
    XWATTR(0, u"z", u"urn:1", u"3"),
    XWSTART(0, u"b", 0),
    XWATTR(0, u"w", u"urn:3", u"4"),
    XWATTR(0, u"v", u"urn:2", u"5"),
    XWSTART(0, u"c", u"urn:4"),
    XWATTR(u"p", u"u", u"urn:5", u"6"),
    XWATTR(u"p", u"t", u"urn:6", u"7"),
    XWATTR(u"", u"s", u"urn:7", u"8"),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("default_ns_attrs"),
    XWSTART(0, u"a", u"urn:a"),
    XWATTR(0, u"x", u"urn:a", u"1"),
    XWATTR(u"", u"y", 0, u"2"),
    XWATTR(0, u"xmlns", u"http://www.w3.org/2000/xmlns/", u"urn:a"),
    XWATTR(u"xmlns", u"q", u"http://www.w3.org/2000/xmlns/", u"urn:q"),
    XWSTART(u"", u"b", u""),
    XWSTART(0, u"c", u"urn:a"),
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("indent_top"),
    XWP(XWP_INDENT, 1),
    {XW_STARTDOC, 2, 0, 0, 0, 0, 0},
    {XW_PI, 0, 0, u"p", u"d", 0, 0},
    {XW_DOCTYPE, 0, 0, u"r", 0, 0, 0},
    XWSTART(0, u"r", 0),
    XWSTR(u"only text"),
    XW0(XW_ENDEL),
    {XW_COMMENT, 0, 0, u"after", 0, 0, 0},
    {XW_WS, 0, 0, u"\n", 0, 0, 0},
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("indent_nested_empty"),
    XWP(XWP_INDENT, 1),
    XWSTART(0, u"r", 0), XWSTART(0, u"a", 0), XWSTART(0, u"b", 0), XW0(XW_ENDEL), XW0(XW_FULLEND),
    XWSTART(0, u"c", 0), {XW_CDATA, 0, 0, u"x", 0, 0, 0}, XW0(XW_ENDEL),
    XWSTART(0, u"d", 0), {XW_COMMENT, 0, 0, u"x", 0, 0, 0}, XW0(XW_ENDEL),
    XWSTART(0, u"e", 0), {XW_RAW, 0, 0, u"<x/>", 0, 0, 0}, XW0(XW_ENDEL),
    XWSTART(0, u"f", 0), {XW_CHARENT, 0x41, 0, 0, 0, 0, 0}, XW0(XW_ENDEL),
    XWSTART(0, u"g", 0), {XW_WS, 0, 0, u" ", 0, 0, 0}, XWSTART(0, u"h", 0), XW0(XW_ENDEL), XW0(XW_ENDEL),
    XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("release_pending"),
    XWSTART(0, u"a", 0), XWSTR(u"t"), XWSTART(0, u"b", 0), XWATTR(0, u"x", 0, u"1"),

    XWS("nulls"),
    XWSTART(0, u"a", 0),
    XWATTR(0, u"n", 0, 0),
    XWATTR(0, 0, 0, u"v"),
    XWEL(0, u"e", 0, u""),
    XWSTR(0),
    {XW_CDATA, 0, 0, 0, 0, 0, 0},
    {XW_COMMENT, 0, 0, 0, 0, 0, 0},
    {XW_PI, 0, 0, u"p", 0, 0, 0},
    {XW_RAW, 0, 0, 0, 0, 0, 0},
    {XW_WS, 0, 0, 0, 0, 0, 0},
    {XW_CHARS, 0, 0, 0, 0, 0, 0},
    {XW_RAWCHARS, ~0u, 0, 0, 0, 0, 0},
    {XW_NAME, 0, 0, 0, 0, 0, 0},
    {XW_NMTOKEN, 0, 0, 0, 0, 0, 0},
    {XW_ENTREF, 0, 0, 0, 0, 0, 0},
    {XW_QNAME, 0, 0, 0, 0, 0, 0},
    {XW_QNAME, 0, 0, u"q", 0, 0, 0},
    {XW_QNAME, 0, 0, u"q", u"", 0, 0},
    {XW_CHARS, 4, 0, u"<&>\r", 0, 0, 0},
    {XW_SURROGATE, 0xD800, 0xDC00, 0, 0, 0, 0},
    {XW_CHARENT, 0, 0, 0, 0, 0, 0},
    {XW_CHARENT, 0xFFFE, 0, 0, 0, 0, 0},
    {XW_CHARENT, 0x9, 0, 0, 0, 0, 0},
    XWSTR(u"\x01"),
    XWSTR(u"\xFFFF"),
    XWSTR(u"\xD83D\xDE00 ok"),
    XWSTR(u"\xDE00"),
    XWSTR(u"y"),
    XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("attr_specials"),
    XWSTART(0, u"a", 0),
    XWATTR(0, u"x", 0, u"\x01"),
    XWATTR(0, u"y", 0, u"a]]>b\xD83D\xDE00"),
    XWATTR(0, u"1z", 0, u"v"),
    XWATTR(u"1p", u"z", u"urn:z", u"v"),
    XW0(XW_FLUSH),
    XWATTR(0, u"after_flush", 0, u"v"),
    XW0(XW_ENDEL),
    XW0(XW_FLUSH),

    XWS("pi_comment_specials"),
    {XW_PI, 0, 0, u"XmL", u"x", 0, 0},
    {XW_PI, 0, 0, u"p", u" lead", 0, 0},
    {XW_PI, 0, 0, u"p", u"?>?>", 0, 0},
    {XW_COMMENT, 0, 0, u"-", 0, 0, 0},
    {XW_COMMENT, 0, 0, u"a---b", 0, 0, 0},
    {XW_COMMENT, 0, 0, u"\x01", 0, 0, 0},
    {XW_CDATA, 0, 0, u"]]>]]>", 0, 0, 0},
    XWSTART(0, u"r", 0),
    {XW_CDATA, 0, 0, u"]]>]]>", 0, 0, 0},
    {XW_CDATA, 0, 0, u"\x01", 0, 0, 0},
    XW0(XW_ENDDOC),
    XW0(XW_FLUSH),

    XWS("prefix_s1"),
    XWSTART(0, u"a", 0), XWATTR(0, u"x", u"urn:1", u"1"), XWATTR(0, u"y", u"urn:2", u"2"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s2"),
    XWSTART(0, u"a", u"urn:a"), XWATTR(u"p", u"u", u"urn:5", u"1"), XWATTR(0, u"t", u"urn:6", u"2"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s3"),
    XWSTART(0, u"a", u"urn:a"), XWATTR(u"p", u"u", u"urn:5", u"1"), XWATTR(u"p", u"t", u"urn:6", u"2"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s4"),
    XWSTART(u"q", u"a", u"urn:a"), XWATTR(u"q", u"t", u"urn:6", u"2"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s5"),
    XWSTART(0, u"a", 0), XWSTART(0, u"b", 0), XWATTR(0, u"x", u"urn:1", u"1"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s6"),
    XWSTART(0, u"a", 0), XWATTR(u"xmlns", u"q", 0, u"urn:q"), XWATTR(0, u"x", u"urn:1", u"1"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s7"),
    XWSTART(0, u"a", 0), XWATTR(u"p", u"u", u"urn:5", u"1"), XWATTR(0, u"x", u"urn:1", u"1"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s8"),
    XWSTART(0, u"a", 0), XWATTR(0, u"x", u"urn:1", u"1"), XW0(XW_ENDEL), XWSTART(0, u"b", 0), XWATTR(0, u"y", u"urn:2", u"1"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s9"),
    XWSTART(u"p1", u"a", u"urn:a"), XWATTR(0, u"x", u"urn:1", u"1"), XW0(XW_ENDDOC), XW0(XW_FLUSH),
    XWS("prefix_s10"),
    XWSTART(u"p", u"a", u"urn:a"), XWSTART(u"p", u"b", u"urn:b"), XWATTR(u"p", u"x", u"urn:a", u"1"), XW0(XW_ENDDOC), XW0(XW_FLUSH),

    XWS("granularity"),
    XWSTART(0, u"a", 0),
    XWSTR(u"0123456789012345678901234567890123456789012345678901234567890123456789"),
    XW0(XW_ENDEL),
    XW0(XW_ENDDOC),
    XWSTART(0, u"b", 0),
    XW0(XW_FLUSH),

    XW0(XW_END)
};

#endif /* VITREO_XMLLITE_INPUTS_H */
