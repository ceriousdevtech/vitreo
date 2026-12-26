// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_combase_paramiid.cpp
/// @brief RoGetParameterizedTypeInstanceIID's computation replayed against
///        tools/oracle_probe/roparamiid/roparamiid_probe.expected (Windows
///        11 combase.dll): every case's HRESULT, IID, signature and the
///        names the locator was asked for.

#include <gtest/gtest.h>

#include "winapi/com/combase/combase_paramiid.hpp"

#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

using namespace vitreo;
using namespace vitreo::winapi::paramiid;

namespace {

std::array<u8, 16> guid(u32 d1, u16 d2, u16 d3, std::array<u8, 8> d4) {
    std::array<u8, 16> g{};
    std::memcpy(g.data(), &d1, 4);
    std::memcpy(g.data() + 4, &d2, 2);
    std::memcpy(g.data() + 6, &d3, 2);
    std::memcpy(g.data() + 8, d4.data(), 8);
    return g;
}

const auto kIVector = guid(0x913337e9, 0x11a1, 0x4345, {0xa3, 0xa2, 0x4e, 0x7f, 0x95, 0x6e, 0x22, 0x2d});
const auto kIMap = guid(0x3c2925fe, 0x8519, 0x45c1, {0xaa, 0x79, 0x19, 0x7b, 0x67, 0x18, 0xc1, 0xc1});
const auto kHandler = guid(0x9de1c535, 0x6ae1, 0x11e0, {0x84, 0xe1, 0x18, 0xa9, 0x05, 0xbc, 0xc5, 0x3f});
const auto kIfc = guid(0x00000035, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46});
const auto kDel = guid(0xa1b2c3d4, 0x1111, 0x2222, {0x33, 0x33, 0x44, 0x44, 0x55, 0x55, 0x66, 0x66});

Name n(const char* s) { return Name{0, s}; }

/// The probe's locator, answering through the record as the builder would.
struct ProbeLocator {
    std::string log;
    u32 operator()(const Name& name, Record& r) {
        log += "[" + name.text + "]";
        const std::string& t = name.text;
        const auto set = [&](Record::Kind k) { r.kind = k; ++r.calls; };
        if (t == "T.IVector`1") { set(Record::Kind::ParameterizedInterface); r.guid = kIVector; r.num_args = 1; return 0; }
        if (t == "T.IMap`2") { set(Record::Kind::ParameterizedInterface); r.guid = kIMap; r.num_args = 2; return 0; }
        if (t == "T.Handler`1") { set(Record::Kind::ParameterizedDelegate); r.guid = kHandler; r.num_args = 1; return 0; }
        if (t == "T.IFoo") { set(Record::Kind::Interface); r.guid = kIfc; return 0; }
        if (t == "T.DFoo") { set(Record::Kind::Delegate); r.guid = kDel; return 0; }
        if (t == "T.RcSimple" || t == "T.IgSimple") {
            set(t == "T.RcSimple" ? Record::Kind::RuntimeClassSimple : Record::Kind::InterfaceGroupSimple);
            r.name = t; r.default_name = n("T.IFoo"); r.guid = kIfc; r.has_guid = true; return 0;
        }
        if (t == "T.RcSimpleNoIid") { set(Record::Kind::RuntimeClassSimple); r.name = t; r.default_name = n("T.IFoo"); return 0; }
        if (t == "T.RcParam") { set(Record::Kind::RuntimeClassParameterized); r.name = t; r.elements = {n("T.IVector`1"), n("Int32")}; return 0; }
        if (t == "T.IgParam") { set(Record::Kind::InterfaceGroupParameterized); r.name = t; r.elements = {n("T.IVector`1"), n("String")}; return 0; }
        if (t == "T.Point") { set(Record::Kind::Struct); r.name = t; r.elements = {n("Single"), n("Int32"), n("T.Inner")}; return 0; }
        if (t == "T.Inner") { set(Record::Kind::Struct); r.name = t; r.elements = {n("UInt8")}; return 0; }
        if (t == "T.Color") { set(Record::Kind::Enum); r.name = t; r.elements = {n("Int32")}; return 0; }
        if (t == "T.Flags") { set(Record::Kind::Enum); r.name = t; r.elements = {n("UInt32")}; return 0; }
        if (t == "T.BadEnum") { set(Record::Kind::Enum); r.name = t; r.elements = {n("Int64")}; return 0; }
        if (t == "T.Nothing") return 0;
        if (t == "T.Twice") { set(Record::Kind::Interface); r.guid = kIfc; ++r.calls; return kE_INVALIDARG; }
        return 0x80070002u;
    }
};

std::map<std::string, std::string> expected_lines() {
    std::map<std::string, std::string> out;
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/roparamiid_probe.expected");
    for (std::string line; std::getline(in, line);) {
        const usize sp = line.find(' ');
        if (sp != std::string::npos) out[line.substr(0, sp)] = line.substr(sp + 1);
    }
    return out;
}

std::string field(const std::string& line, const std::string& key) {
    const usize at = line.find(key + "=");
    if (at == std::string::npos) return {};
    const usize start = at + key.size() + 1;
    if (key == "sig") return line.substr(start);
    return line.substr(start, line.find(' ', start) - start);
}

void check(const std::map<std::string, std::string>& ex, const std::string& label, std::vector<Name> names,
           u32 locator_fail = 0) {
    SCOPED_TRACE(label);
    auto it = ex.find(label);
    ASSERT_NE(it, ex.end());
    ProbeLocator loc;
    const Locate locate = [&](const Name& name, Record& r) -> u32 {
        if (locator_fail) { loc.log += "[" + name.text + "]"; return locator_fail; }
        return loc(name, r);
    };
    const vitreo::winapi::paramiid::Result r = compute(names, locate);
    char hr[16];
    std::snprintf(hr, sizeof hr, "0x%08x", r.hr);
    EXPECT_EQ(field(it->second, "hr"), hr);
    const std::array<u8, 16> zero{};
    EXPECT_EQ(field(it->second, "iid"), guid_text(r.hr == kS_OK ? r.iid : zero));
    const std::string locate_field = field(it->second, "locate");
    const usize names_at = locate_field.find_first_not_of("0123456789");
    EXPECT_EQ(names_at == std::string::npos ? std::string{} : locate_field.substr(names_at), loc.log);
    if (r.hr == kS_OK && it->second.find("sig=") != std::string::npos) EXPECT_EQ(field(it->second, "sig"), r.signature);
}

}  // namespace

TEST(CombaseParamIid, MatchesWindows) {
    const auto ex = expected_lines();
    ASSERT_FALSE(ex.empty());
    for (const char* b : {"UInt8", "Int16", "UInt16", "Int32", "UInt32", "Int64", "UInt64", "Single", "Double",
                          "Boolean", "Char16", "String", "Guid", "Object", "Int8", "Char", "int"})
        check(ex, std::string("base_") + b, {n("T.IVector`1"), n(b)});
    for (const char* t : {"T.IFoo", "T.DFoo", "T.RcSimple", "T.RcSimpleNoIid", "T.RcParam", "T.IgSimple", "T.IgParam",
                          "T.Point", "T.Color", "T.Flags", "T.BadEnum", "T.Nothing", "T.Twice", "T.Unknown"})
        check(ex, std::string("arg_") + t, {n("T.IVector`1"), n(t)});
    check(ex, "nested_map", {n("T.IMap`2"), n("String"), n("T.IVector`1"), n("Int32")});
    check(ex, "pdelegate", {n("T.Handler`1"), n("T.IVector`1"), n("Guid")});
    check(ex, "arg_pdelegate", {n("T.IVector`1"), n("T.Handler`1"), n("Int32")});
    check(ex, "locator_fails", {n("T.IVector`1"), n("Int32")}, 0x80004005u);
    check(ex, "too_few", {n("T.IVector`1")});
    check(ex, "too_many", {n("T.IVector`1"), n("Int32"), n("Int32")});
    check(ex, "not_parameterized", {n("T.IFoo")});
    check(ex, "base_alone", {n("Int32")});
    check(ex, "zero_count", {});
}
