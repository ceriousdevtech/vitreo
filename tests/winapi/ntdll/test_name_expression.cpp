/// @file test_name_expression.cpp
/// @brief FsRtlIsNameInExpression semantics replayed against
///        tools/oracle_probe/ntquerydir_expr_probe{32,64}.expected.
///
/// The probe lists, per expression, the entries NTFS returned with each
/// entry's 8.3 short name; the "(null)" block is the whole corpus. NTFS
/// returns an entry when the expression matches its long name or its short
/// name, so an entry is expected exactly when directory_entry_in_expression
/// accepts one of the two.

#include <gtest/gtest.h>
#include "winapi/system/ntdll/io/name_expression.hpp"

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using namespace vitreo::winapi;

namespace {

std::u16string decode(const std::string& text) {
    std::u16string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text.compare(i, 2, "\\u") == 0 && i + 6 <= text.size()) {
            out.push_back(static_cast<char16_t>(std::stoul(text.substr(i + 2, 4), nullptr, 16)));
            i += 5;
        } else {
            out.push_back(static_cast<char16_t>(text[i]));
        }
    }
    return out;
}

struct Entry {
    std::u16string name, short_name;
};

struct Block {
    std::u16string expression;
    bool null_expression = false;
    std::vector<Entry> entries;
    std::string end;
};

std::vector<Block> parse(const char* file) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "../../oracle_data" / file;
    std::ifstream in(path);
    EXPECT_TRUE(in.is_open()) << path;
    std::vector<Block> blocks;
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("expr=\"", 0) == 0) {
            const std::string inner = line.substr(6, line.size() - 7);
            blocks.push_back({decode(inner), inner == "(null)", {}, {}});
        } else if (line.rfind("  end=", 0) == 0 && !blocks.empty()) {
            blocks.back().end = line.substr(6, 10);
        } else if (line.rfind("  ", 0) == 0 && !blocks.empty()) {
            const std::string body = line.substr(2);
            const auto split = body.find(" short=");
            blocks.back().entries.push_back(
                {decode(body.substr(0, split)), split == std::string::npos ? u"" : decode(body.substr(split + 7))});
        }
    }
    return blocks;
}

void replay(const char* file) {
    const auto blocks = parse(file);
    ASSERT_EQ(blocks.size(), 43u);
    ASSERT_TRUE(blocks.front().null_expression);
    const auto& corpus = blocks.front().entries;
    ASSERT_EQ(corpus.size(), 20u);
    for (const Block& block : blocks) {
        if (block.null_expression || block.end == "0xc0000033") continue;
        std::set<std::u16string> returned;
        for (const Entry& e : block.entries) returned.insert(e.name);
        for (const Entry& e : corpus) {
            const bool predicted = directory_entry_in_expression(block.expression, e.name) ||
                                   (!e.short_name.empty() && is_name_in_expression(block.expression, e.short_name));
            EXPECT_EQ(predicted, returned.count(e.name) == 1)
                << file << " expr=" << std::string(block.expression.begin(), block.expression.end())
                << " entry=" << std::string(e.name.begin(), e.name.end());
        }
        EXPECT_EQ(block.end, returned.empty() ? "0xc000000f" : "0x80000006") << file;
    }
}

}  // namespace

TEST(NameExpression, ReplaysNtQueryDirectoryProbe64) { replay("ntquerydir_expr_probe64.expected"); }

TEST(NameExpression, ReplaysNtQueryDirectoryProbe32) { replay("ntquerydir_expr_probe32.expected"); }

// files_meta_probe rows behind the Win32 translation (file_search.cpp).
TEST(NameExpression, Win32TranslationMatchesFindFirstFile) {
    EXPECT_EQ(win32_to_nt_expression(u"*.*"), u"*");
    EXPECT_EQ(win32_to_nt_expression(u"*."), u"<");
    EXPECT_EQ(win32_to_nt_expression(u"noext.*"), u"noext\"*");
    EXPECT_EQ(win32_to_nt_expression(u"?????"), u">>>>>");
    EXPECT_EQ(win32_to_nt_expression(u"*.tx?"), u"*.tx>");
}
