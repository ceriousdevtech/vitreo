// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_sxs_private_search.cpp
/// @brief Private-assembly search and identity matching against
/// tests/oracle_data/actctx_private_search.{x64,x86}.expected (Windows 11,
/// winoracle, tools/oracle_probe/actctx_private_search). Each case below lays
/// out the same files as the probe's case of that name; whether the context
/// is generated and which manifest path binds come from the .expected file.

#include <gtest/gtest.h>

#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/common/sxs/sxs_context.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

#ifndef VITREO_ORACLE_PROBE_DIR
#define VITREO_ORACLE_PROBE_DIR "tests/oracle_data"
#endif

namespace vitreo::winapi::sxs {
namespace {

void put16(std::vector<u8>& b, usize at, u16 v) { b[at] = u8(v); b[at + 1] = u8(v >> 8); }
void put32(std::vector<u8>& b, usize at, u32 v) { for (int i = 0; i < 4; ++i) b[at + i] = u8(v >> (8 * i)); }

struct Resource {
    int id;        // > 0 integer name; -1 the string name "PA"
    u16 language;
    std::string body;
};

// A minimal PE image (PE32 or PE32+) whose only section holds a resource
// tree with the given RT_MANIFEST resources (PE format "The .rsrc Section":
// string-named entries first, then integer IDs ascending).
std::vector<u8> pe_with_manifests(bool x64, std::vector<Resource> resources) {
    std::stable_sort(resources.begin(), resources.end(), [](const Resource& a, const Resource& b) {
        if ((a.id < 0) != (b.id < 0)) return a.id < 0;
        return a.id < b.id;
    });
    constexpr u32 kRva = 0x1000, kRaw = 0x200;
    std::vector<u8> rsrc;
    const auto grow = [&](usize n) { const usize at = rsrc.size(); rsrc.resize(at + n, 0); return at; };
    // Root: one ID entry, RT_MANIFEST.
    const usize root = grow(16 + 8);
    const usize type_dir = grow(16 + 8 * resources.size());
    put16(rsrc, root + 14, 1);
    put32(rsrc, root + 16, 24);
    put32(rsrc, root + 20, 0x80000000u | u32(type_dir));
    u16 named = 0;
    for (const Resource& r : resources) named += r.id < 0;
    put16(rsrc, type_dir + 12, named);
    put16(rsrc, type_dir + 14, u16(resources.size() - named));
    std::vector<usize> data_entries;
    for (usize i = 0; i < resources.size(); ++i) {
        const usize name_dir = grow(16 + 8);
        put16(rsrc, name_dir + 14, 1);
        put32(rsrc, name_dir + 16, resources[i].language);
        const usize entry = grow(16);
        put32(rsrc, name_dir + 20, u32(entry));
        data_entries.push_back(entry);
        const usize slot = type_dir + 16 + 8 * i;
        if (resources[i].id < 0) {
            const usize text = grow(2 + 4);
            put16(rsrc, text, 2);
            put16(rsrc, text + 2, 'P');
            put16(rsrc, text + 4, 'A');
            put32(rsrc, slot, 0x80000000u | u32(text));
        } else {
            put32(rsrc, slot, u32(resources[i].id));
        }
        put32(rsrc, slot + 4, 0x80000000u | u32(name_dir));
    }
    for (usize i = 0; i < resources.size(); ++i) {
        const usize at = grow(resources[i].body.size() + 8);
        std::copy(resources[i].body.begin(), resources[i].body.end(), rsrc.begin() + at);
        put32(rsrc, data_entries[i], kRva + u32(at));
        put32(rsrc, data_entries[i] + 4, u32(resources[i].body.size()));
    }
    const u32 rsrc_size = u32((rsrc.size() + 0x1ff) & ~usize(0x1ff));
    std::vector<u8> image(kRaw + rsrc_size, 0);
    image[0] = 'M'; image[1] = 'Z';
    put32(image, 0x3c, 0x40);
    put32(image, 0x40, 0x00004550);
    const usize coff = 0x44;
    put16(image, coff, x64 ? 0x8664 : 0x14c);
    put16(image, coff + 2, 1);
    const u16 optional_size = x64 ? 0xf0 : 0xe0;
    put16(image, coff + 16, optional_size);
    put16(image, coff + 18, 0x2102);
    const usize opt = coff + 20;
    put16(image, opt, x64 ? 0x20b : 0x10b);
    put32(image, opt + 32, 0x1000);  // SectionAlignment
    put32(image, opt + 36, 0x200);   // FileAlignment
    put32(image, opt + 56, kRva + ((rsrc_size + 0xfff) & ~0xfffu));  // SizeOfImage
    put32(image, opt + 60, kRaw);    // SizeOfHeaders
    const usize dirs = opt + (x64 ? 112 : 96);
    put32(image, dirs - 4, 16);      // NumberOfRvaAndSizes
    put32(image, dirs + 2 * 8, kRva);
    put32(image, dirs + 2 * 8 + 4, u32(rsrc.size()));
    const usize section = opt + optional_size;
    std::memcpy(&image[section], ".rsrc", 5);
    put32(image, section + 8, u32(rsrc.size()));
    put32(image, section + 12, kRva);
    put32(image, section + 16, rsrc_size);
    put32(image, section + 20, kRaw);
    put32(image, section + 36, 0x40000040u);
    std::copy(rsrc.begin(), rsrc.end(), image.begin() + kRaw);
    return image;
}

std::string identity_manifest(const std::string& attrs) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
           "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">"
           "<assemblyIdentity " + attrs + "/><file name=\"pa.dll\"/></assembly>\n";
}

std::string app_manifest(const std::string& ref) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
           "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">"
           "<dependency><dependentAssembly><assemblyIdentity " + ref +
           "/></dependentAssembly></dependency></assembly>\n";
}

enum class Kind { Manifest, Dll, NotPe };
struct File {
    std::string path;
    Kind kind;
    std::vector<Resource> resources;  // Dll: attrs in body (identity attributes)
    std::string attrs;                // Manifest
};
struct Case {
    std::string name;
    std::string ref;
    std::vector<File> files;
};

const std::string DEF = "type=\"win32\" name=\"pa\" version=\"1.0.0.0\"";
const std::string FF_REF = DEF + " language=\"*\"";
const std::string V9 = "type=\"win32\" name=\"pa\" version=\"9.0.0.0\"";
constexpr u16 EN = 1033;

File manifest(std::string path, std::string attrs) { return {std::move(path), Kind::Manifest, {}, std::move(attrs)}; }
File dll(std::string path, std::vector<Resource> r) { return {std::move(path), Kind::Dll, std::move(r), {}}; }
File not_pe(std::string path) { return {std::move(path), Kind::NotPe, {}, {}}; }

std::vector<Case> cases(const std::string& arch) {
    const std::string lang = [](const char* l) { return DEF + " language=\"" + l + "\""; }("en-us");
    const auto L = [](const char* l) { return DEF + " language=\"" + l + "\""; };
    return {
        {"res1", FF_REF, {dll("pa.dll", {{1, EN, DEF}})}},
        {"res2", FF_REF, {dll("pa.dll", {{2, EN, DEF}})}},
        {"res3", FF_REF, {dll("pa.dll", {{3, EN, DEF}})}},
        {"res16", FF_REF, {dll("pa.dll", {{16, EN, DEF}})}},
        {"res17", FF_REF, {dll("pa.dll", {{17, EN, DEF}})}},
        {"res_named", FF_REF, {dll("pa.dll", {{-1, EN, DEF}})}},
        {"res2_lang0", FF_REF, {dll("pa.dll", {{2, 0, DEF}})}},
        {"res2_lang1031", FF_REF, {dll("pa.dll", {{2, 1031, DEF}})}},
        {"res1_wrong_res2_right", FF_REF, {dll("pa.dll", {{1, EN, V9}, {2, EN, DEF}})}},
        {"res1_right_res2_wrong", FF_REF, {dll("pa.dll", {{1, EN, DEF}, {2, EN, V9}})}},
        {"res2_wrong_res3_right", FF_REF, {dll("pa.dll", {{2, EN, V9}, {3, EN, DEF}})}},
        {"file_manifest", FF_REF, {manifest("pa.manifest", DEF)}},
        {"sub_dll_res1", FF_REF, {dll("pa/pa.dll", {{1, EN, DEF}})}},
        {"sub_dll_res2", FF_REF, {dll("pa/pa.dll", {{2, EN, DEF}})}},
        {"sub_manifest", FF_REF, {manifest("pa/pa.manifest", DEF)}},
        {"order_all4", FF_REF,
         {dll("pa.dll", {{2, EN, DEF}}), manifest("pa.manifest", DEF), dll("pa/pa.dll", {{2, EN, DEF}}),
          manifest("pa/pa.manifest", DEF)}},
        {"order_manifest_vs_sub", FF_REF, {manifest("pa.manifest", DEF), dll("pa/pa.dll", {{1, EN, DEF}})}},
        {"dll_nomanifest_then_file", FF_REF, {dll("pa.dll", {}), manifest("pa.manifest", DEF)}},
        {"dll_wrongver_then_file", FF_REF, {dll("pa.dll", {{2, EN, V9}}), manifest("pa.manifest", DEF)}},
        {"file_wrongver_then_sub", FF_REF, {manifest("pa.manifest", V9), manifest("pa/pa.manifest", DEF)}},
        {"file_wrongname_then_sub", FF_REF,
         {manifest("pa.manifest", "type=\"win32\" name=\"other\" version=\"1.0.0.0\""), manifest("pa/pa.manifest", DEF)}},
        {"file_malformed_then_sub", FF_REF,
         {manifest("pa.manifest", DEF + " <<"), manifest("pa/pa.manifest", DEF)}},
        {"dll_notpe_then_file", FF_REF, {not_pe("pa.dll"), manifest("pa.manifest", DEF)}},
        {"none", FF_REF, {}},
        {"ver_higher", FF_REF, {manifest("pa.manifest", "type=\"win32\" name=\"pa\" version=\"1.0.0.1\"")}},
        {"ver_lower", "type=\"win32\" name=\"pa\" version=\"1.0.0.1\" language=\"*\"", {manifest("pa.manifest", DEF)}},
        {"ver_3part_ref", "type=\"win32\" name=\"pa\" version=\"1.0.0\" language=\"*\"", {manifest("pa.manifest", DEF)}},
        {"ver_missing_ref", "type=\"win32\" name=\"pa\" language=\"*\"", {manifest("pa.manifest", DEF)}},
        {"ver_missing_def", FF_REF, {manifest("pa.manifest", "type=\"win32\" name=\"pa\"")}},
        {"name_case", FF_REF, {manifest("pa.manifest", "type=\"win32\" name=\"PA\" version=\"1.0.0.0\"")}},
        {"name_case_ref", "type=\"win32\" name=\"Pa\" version=\"1.0.0.0\" language=\"*\"", {manifest("pa.manifest", DEF)}},
        {"type_case", FF_REF, {manifest("pa.manifest", "type=\"Win32\" name=\"pa\" version=\"1.0.0.0\"")}},
        {"type_missing_def", FF_REF, {manifest("pa.manifest", "name=\"pa\" version=\"1.0.0.0\"")}},
        {"type_missing_ref", "name=\"pa\" version=\"1.0.0.0\" language=\"*\"", {manifest("pa.manifest", DEF)}},
        {"type_missing_both", "name=\"pa\" version=\"1.0.0.0\"", {manifest("pa.manifest", "name=\"pa\" version=\"1.0.0.0\"")}},
        {"type_other_both", "type=\"foo\" name=\"pa\" version=\"1.0.0.0\"",
         {manifest("pa.manifest", "type=\"foo\" name=\"pa\" version=\"1.0.0.0\"")}},
        {"token_ref_only", FF_REF + " publicKeyToken=\"0123456789abcdef\"", {manifest("pa.manifest", DEF)}},
        {"token_def_only", FF_REF, {manifest("pa.manifest", DEF + " publicKeyToken=\"0123456789abcdef\"")}},
        {"token_both", FF_REF + " publicKeyToken=\"0123456789abcdef\"",
         {manifest("pa.manifest", DEF + " publicKeyToken=\"0123456789abcdef\"")}},
        {"token_case", FF_REF + " publicKeyToken=\"0123456789ABCDEF\"",
         {manifest("pa.manifest", DEF + " publicKeyToken=\"0123456789abcdef\"")}},
        {"arch_def_star_ref_none", FF_REF, {manifest("pa.manifest", DEF + " processorArchitecture=\"*\"")}},
        {"arch_def_star_ref_star", FF_REF + " processorArchitecture=\"*\"",
         {manifest("pa.manifest", DEF + " processorArchitecture=\"*\"")}},
        {"arch_def_upper_ref_own", FF_REF + " processorArchitecture=\"" + arch + "\"",
         {manifest("pa.manifest", DEF + " processorArchitecture=\"" + arch + "\"")}},
        {"arch_msil_def_ref_none", FF_REF, {manifest("pa.manifest", DEF + " processorArchitecture=\"msil\"")}},
        {"arch_neutral_def_ref_none", FF_REF, {manifest("pa.manifest", DEF + " processorArchitecture=\"neutral\"")}},
        {"arch_wow64_ref", "type=\"win32\" name=\"pa\" version=\"1.0.0.0\" processorArchitecture=\"wow64\"",
         {manifest("pa.manifest", DEF + " processorArchitecture=\"wow64\"")}},
        {"lang_refstar_defen", FF_REF, {manifest("pa.manifest", lang)}},
        {"lang_refstar_defstar", FF_REF, {manifest("pa.manifest", L("*"))}},
        {"lang_refnone_defen", DEF, {manifest("pa.manifest", lang)}},
        {"lang_refnone_defstar", DEF, {manifest("pa.manifest", L("*"))}},
        {"lang_refneutral_defnone", L("neutral"), {manifest("pa.manifest", DEF)}},
        {"lang_en_culture_manifest", lang, {manifest("en-us/pa.manifest", lang)}},
        {"lang_en_culture_sub_manifest", lang, {manifest("en-us/pa/pa.manifest", lang)}},
        {"lang_en_culture_dll", lang, {dll("en-us/pa.dll", {{1, EN, lang}})}},
        {"lang_en_culture_sub_dll", lang, {dll("en-us/pa/pa.dll", {{2, EN, lang}})}},
        {"lang_en_appdir", lang, {manifest("pa.manifest", lang)}},
        {"lang_en_ref_neutral_def_appdir", lang, {manifest("pa.manifest", DEF)}},
        {"lang_en_parent_culture_dir", lang, {manifest("en/pa.manifest", lang)}},
        {"lang_en_def_upper", lang, {manifest("en-us/pa.manifest", L("EN-US"))}},
        {"lang_en_def_en", lang, {manifest("en/pa.manifest", L("en"))}},
        {"lang_refstar_culture_only", FF_REF, {manifest("en-us/pa.manifest", lang)}},
        {"lang_order_culture_vs_appdir", lang, {manifest("pa.manifest", lang), manifest("en-us/pa.manifest", lang)}},
        {"lang_star_both", FF_REF, {manifest("pa.manifest", DEF), manifest("en-us/pa.manifest", lang)}},
        {"lang_star_en_dir", FF_REF, {manifest("en/pa.manifest", L("en"))}},
        {"lang_star_frbe_dir", FF_REF, {manifest("fr-be/pa.manifest", L("fr-be"))}},
        {"lang_star_culture_neutral_def", FF_REF, {manifest("en-us/pa.manifest", DEF)}},
        {"lang_star_culture_dll", FF_REF, {dll("en-us/pa.dll", {{2, EN, lang}})}},
        {"lang_star_empty_culture_dir", FF_REF, {manifest("pa.manifest", DEF), not_pe("en-us/readme.txt")}},
        {"lang_star_culture_wrong_then_appdir", FF_REF,
         {manifest("pa.manifest", DEF), manifest("en-us/pa.manifest", V9 + " language=\"en-us\"")}},
        {"lang_frbe_fr_dir", L("fr-be"), {manifest("fr/pa.manifest", L("fr-be"))}},
        {"lang_frbe_fr_def", L("fr-be"), {manifest("fr/pa.manifest", L("fr"))}},
        {"lang_frbe_enus_dir", L("fr-be"), {manifest("en-us/pa.manifest", lang)}},
        {"lang_frbe_own_dir", L("fr-be"), {manifest("fr-be/pa.manifest", L("fr-be"))}},
        {"lang_frbe_neutral_appdir", L("fr-be"), {manifest("pa.manifest", DEF)}},
        {"lang_frbe_neutral_in_dir", L("fr-be"), {manifest("fr-be/pa.manifest", DEF)}},
        {"lang_ref_neutral_culture_only", DEF, {manifest("en-us/pa.manifest", DEF)}},
        {"res_named_and_2", FF_REF, {dll("pa.dll", {{-1, EN, V9}, {2, EN, DEF}})}},
        {"sub_notpe_then_manifest", FF_REF, {not_pe("pa/pa.dll"), manifest("pa/pa.manifest", DEF)}},
        {"def_extra_attr", FF_REF, {manifest("pa.manifest", DEF + " foo=\"bar\"")}},
        // The launch cases generate the process default context from the
        // executable's RT_MANIFEST 1; the generation is the same.
        {"launch_res2", FF_REF, {dll("pa.dll", {{2, EN, DEF}})}},
        {"launch_res1", FF_REF, {dll("pa.dll", {{1, EN, DEF}})}},
        {"launch_missing", FF_REF, {}},
        {"launch_wrongver", FF_REF, {manifest("pa.manifest", "type=\"win32\" name=\"pa\" version=\"2.0.0.0\"")}},
    };
}

std::map<std::string, std::string> read_expected(const std::string& bits) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/actctx_private_search." + bits + ".expected");
    std::map<std::string, std::string> out;
    std::string line;
    while (std::getline(in, line)) {
        const usize eq = line.find('=');
        if (eq != std::string::npos) out[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}

class SxsPrivateSearch : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        root = std::filesystem::temp_directory_path() / ("vitreo_sxs_private_" + std::to_string(::getpid()));
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root.string())).is_ok());
    }
    void TearDown() override { std::filesystem::remove_all(root); }

    void write(const std::string& relative, const std::vector<u8>& bytes) {
        const auto path = root / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                     static_cast<std::streamsize>(bytes.size()));
    }
    static std::vector<u8> text(const std::string& s) { return {s.begin(), s.end()}; }

    std::filesystem::path root;
    capsule::Vfs vfs;
};

TEST_P(SxsPrivateSearch, MatchesWindows) {
    const bool x64 = GetParam();
    const std::string arch = x64 ? "amd64" : "x86";
    const auto expected = read_expected(x64 ? "x64" : "x86");
    ASSERT_EQ(expected.count("probe"), 1u) << "missing actctx_private_search .expected";
    usize checked = 0;
    for (const Case& c : cases(arch)) {
        const std::string dir = "case_" + c.name;
        for (const File& f : c.files) {
            const std::string path = dir + "/" + f.path;
            switch (f.kind) {
            case Kind::Manifest: write(path, text(identity_manifest(f.attrs))); break;
            case Kind::NotPe: write(path, text("this is not a PE image\n")); break;
            case Kind::Dll: {
                std::vector<Resource> r = f.resources;
                for (Resource& each : r) each.body = identity_manifest(each.body);
                write(path, pe_with_manifests(x64, std::move(r)));
                break;
            }
            }
        }
        const std::string app = app_manifest(c.ref);
        ContextRequest request;
        request.manifest = {reinterpret_cast<const u8*>(app.data()), app.size()};
        request.manifest_path = "C:\\" + dir + "\\app.manifest";
        request.root_directory = "C:\\" + dir;
        request.application_dir = "C:\\" + dir;
        request.architecture = arch;
        const ContextResult r = build_context(vfs, request);

        const bool launch = c.name.rfind("launch_", 0) == 0;
        const auto outcome = expected.find(c.name + (launch ? ".CreateProcess" : ".CreateActCtx"));
        ASSERT_NE(outcome, expected.end()) << c.name;
        const bool binds = outcome->second.rfind("1", 0) == 0;
        EXPECT_EQ(static_cast<bool>(r.data), binds) << c.name << ": " << r.detail;
        if (!r.data) {
            EXPECT_EQ(r.error, kErrorSxsCantGenActCtx) << c.name;
        } else if (const auto path = expected.find(c.name + ".assembly2.manifest"); path != expected.end()) {
            ASSERT_GE(r.data->assemblies.size(), 2u) << c.name;
            std::string want = path->second;
            ASSERT_EQ(want.rfind("<CASE>", 0), 0u) << c.name;
            want = "C:\\" + dir + want.substr(6);
            EXPECT_EQ(r.data->assemblies[1].manifest_path, want) << c.name;
            EXPECT_EQ(r.data->redirect_dll("pa.dll").has_value(), true) << c.name;
        }
        ++checked;
    }
    EXPECT_EQ(checked, 83u);
}

INSTANTIATE_TEST_SUITE_P(Bitness, SxsPrivateSearch, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? std::string("x64") : std::string("x86"); });

}  // namespace
}  // namespace vitreo::winapi::sxs
