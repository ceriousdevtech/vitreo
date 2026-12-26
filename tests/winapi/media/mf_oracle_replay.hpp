// Reader for the winoracle recordings (tests/oracle_data/<probe><bits>.expected)
// the tests replay. Row grammar (tools/oracle_probe/mf_probe_common.h):
//   "<name> -> <hresult hex8>[ <rest>]"   one call and what it reported
//   "bits: <row>"                         a row whose value differs by bitness
//   "== <section>"                        section header
// A test cites the row it replays by its <name>.
#pragma once

#include <gtest/gtest.h>

#include <vitreo/common.hpp>

#include <cstdlib>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace vitreo::winapi::mftest {

struct Row {
    std::string name;
    u32 hr{0};
    std::string rest;   // text after the HRESULT (may be empty)
    std::string line;   // whole line (without "bits: ")
};

class Recording {
public:
    /// @p bits 64 or 32. Fails the test when the file is missing.
    static Recording load(const std::string& probe, int bits) {
        Recording r;
        const std::string path = std::string(VITREO_ORACLE_PROBE_DIR) + "/" + probe +
                                 std::to_string(bits) + ".expected";
        std::ifstream in(path, std::ios::binary);
        EXPECT_TRUE(in.good()) << path;
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string text = ss.str();
        std::string section;
        usize pos = 0;
        while (pos < text.size()) {
            usize nl = text.find('\n', pos);
            if (nl == std::string::npos) nl = text.size();
            usize end = nl;
            if (end > pos && text[end - 1] == '\r') --end;
            std::string line = text.substr(pos, end - pos);
            pos = nl + 1;
            if (line.rfind("== ", 0) == 0) {
                section = line.substr(3);
                continue;
            }
            if (line.rfind("bits: ", 0) == 0) line = line.substr(6);
            r.m_lines.push_back({section, line});
        }
        return r;
    }

    /// Every line of @p section, in order.
    [[nodiscard]] std::vector<std::string> section(const std::string& title) const {
        std::vector<std::string> out;
        for (const auto& l : m_lines) if (l.section == title) out.push_back(l.text);
        return out;
    }

    /// The first row named @p name (in @p sec when given). Fails the test
    /// when absent.
    [[nodiscard]] Row row(const std::string& name, const std::string& sec = "") const {
        auto r = find(name, sec);
        EXPECT_TRUE(r.has_value()) << "no recorded row '" << name << "'";
        return r.value_or(Row{});
    }
    [[nodiscard]] std::optional<Row> find(const std::string& name, const std::string& sec = "") const {
        const std::string key = name + " -> ";
        for (const auto& l : m_lines) {
            if (!sec.empty() && l.section != sec) continue;
            if (l.text.rfind(key, 0) != 0) continue;
            Row r;
            r.name = name;
            r.line = l.text;
            const std::string tail = l.text.substr(key.size());
            r.hr = static_cast<u32>(std::strtoul(tail.substr(0, 8).c_str(), nullptr, 16));
            r.rest = tail.size() > 9 ? tail.substr(9) : "";
            return r;
        }
        return std::nullopt;
    }
    /// The text after @p prefix of the first line starting with it (rows
    /// that are facts rather than calls: "contiguous content: ...").
    [[nodiscard]] std::string fact(const std::string& prefix) const {
        for (const auto& l : m_lines) {
            if (l.text.rfind(prefix, 0) == 0) return l.text.substr(prefix.size());
        }
        ADD_FAILURE() << "no recorded line starting '" << prefix << "'";
        return {};
    }
    /// Rows whose name starts with @p prefix.
    [[nodiscard]] std::vector<Row> rows_with_prefix(const std::string& prefix) const {
        std::vector<Row> out;
        for (const auto& l : m_lines) {
            if (l.text.rfind(prefix, 0) != 0) continue;
            const usize arrow = l.text.find(" -> ");
            if (arrow == std::string::npos) continue;
            if (auto r = find(l.text.substr(0, arrow), l.section)) out.push_back(*r);
        }
        return out;
    }

private:
    struct Line {
        std::string section;
        std::string text;
    };
    std::vector<Line> m_lines;
};

/// Integer token after "key=" in @p text (decimal, or hex with 0x).
inline std::optional<long long> field(const std::string& text, const std::string& key) {
    const std::string k = key + "=";
    usize at = 0;
    while ((at = text.find(k, at)) != std::string::npos) {
        if (at == 0 || text[at - 1] == ' ') {
            return std::strtoll(text.c_str() + at + k.size(), nullptr, 0);
        }
        at += k.size();
    }
    return std::nullopt;
}
/// Word token after "key=" in @p text.
inline std::string word(const std::string& text, const std::string& key) {
    const std::string k = key + "=";
    usize at = 0;
    while ((at = text.find(k, at)) != std::string::npos) {
        if (at == 0 || text[at - 1] == ' ') {
            const usize start = at + k.size();
            const usize end = text.find(' ', start);
            return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        }
        at += k.size();
    }
    return {};
}

} // namespace vitreo::winapi::mftest
