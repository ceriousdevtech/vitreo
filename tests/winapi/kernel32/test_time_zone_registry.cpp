// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_time_zone_registry.cpp
/// @brief The generated time-zone registry against Windows' layout and rules
///        (tools/oracle_probe/tz_registry_probe.c ->
///        tests/oracle_data/tz_registry_probe{32,64}.expected; x86 = x64).
///
/// The rules come from CLDR + IANA; where IANA and Windows agree on a year,
/// the generated REG_TZI_FORMAT must equal Windows' bytes.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include "capsule/registry/registry.hpp"
#include "winapi/kernel32/system/time_zone_registry.hpp"

#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;

namespace {

/// "zone [K]" sections of the recording: value name -> bytes (binary) or
/// text, and Dynamic DST values.
struct Recorded {
    std::map<std::string, std::vector<u8>> values;
    std::map<std::string, std::vector<u8>> dynamic;
};

std::map<std::string, Recorded> read_recording() {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/kernel32/")) + "/oracle_data/tz_registry_probe64.expected";
    std::ifstream in(path);
    std::map<std::string, Recorded> out;
    std::string line, zone;
    bool dynamic = false;
    while (std::getline(in, line)) {
        if (line.rfind("zone [", 0) == 0) {
            zone = line.substr(6, line.find(']') - 6);
            dynamic = false;
            continue;
        }
        if (line.rfind(" dynamic open=", 0) == 0) { dynamic = true; continue; }
        if (zone.empty() || line.rfind("  value [", 0) != 0) continue;
        const std::string name = line.substr(9, line.find(']') - 9);
        if (line.find("type=3") == std::string::npos) continue;
        std::istringstream bytes(line.substr(line.find(" = ") + 3));
        std::vector<u8> data;
        std::string hex;
        while (bytes >> hex) data.push_back(static_cast<u8>(std::stoul(hex, nullptr, 16)));
        (dynamic ? out[zone].dynamic : out[zone].values)[name] = data;
    }
    return out;
}

std::vector<u8> binary(capsule::Registry& reg, const std::wstring& path, const std::wstring& name) {
    auto key = reg.open_key(capsule::HKEY_LOCAL_MACHINE, path, false);
    if (key.is_err()) return {};
    auto v = reg.query_value(key.value(), name);
    reg.close_key(key.value());
    if (v.is_err() || v.value().type != capsule::RegType::Binary) return {};
    return std::get<std::vector<u8>>(v.value().data);
}

const std::wstring kZones = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones\\";

}  // namespace

TEST(TimeZoneRegistry, PublishesWindowsLayoutWithCldrIanaRules) {
    capsule::Registry reg;
    const auto start = std::chrono::steady_clock::now();
    winapi::publish_time_zone_registry(reg);
    const auto first_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    std::fprintf(stderr, "[tz] first publish %lld ms\n", static_cast<long long>(first_ms));

    const auto recording = read_recording();
    ASSERT_TRUE(recording.contains("Mountain Standard Time"));

    // TZI: the standing rules, byte for byte.
    for (const char* zone : {"Mountain Standard Time", "UTC", "W. Europe Standard Time"}) {
        SCOPED_TRACE(zone);
        const std::wstring key = kZones + std::wstring(zone, zone + std::strlen(zone));
        EXPECT_EQ(binary(reg, key, L"TZI"), recording.at(zone).values.at("TZI"));
        auto k = reg.open_key(capsule::HKEY_LOCAL_MACHINE, key, false);
        ASSERT_TRUE(k.is_ok());
        for (const wchar_t* text : {L"Display", L"Std", L"Dlt"}) {
            auto v = reg.query_value(k.value(), text);
            ASSERT_TRUE(v.is_ok()) << "missing value";
            EXPECT_EQ(v.value().type, capsule::RegType::Sz);
        }
        reg.close_key(k.value());
    }
    // Std / Dlt are the names GetTimeZoneInformation reports.
    {
        auto k = reg.open_key(capsule::HKEY_LOCAL_MACHINE, kZones + L"Mountain Standard Time", false);
        ASSERT_TRUE(k.is_ok());
        EXPECT_EQ(std::get<std::wstring>(reg.query_value(k.value(), L"Std").value().data), L"Mountain Standard Time");
        EXPECT_EQ(std::get<std::wstring>(reg.query_value(k.value(), L"Dlt").value().data), L"Mountain Daylight Time");
        EXPECT_EQ(std::get<std::wstring>(reg.query_value(k.value(), L"Display").value().data).rfind(L"(UTC-07:00) ", 0), 0u);
        reg.close_key(k.value());
    }
    // Dynamic DST years IANA and Windows agree on (Mountain 2006 / 2007;
    // Morocco 2012-2017 (a Ramadan break inside daylight time) and 2020-2025
    // (Ramadan as Windows' standard time). Windows' 2018/2019 entries describe
    // the 2018 switch to permanent +01 its own way, and its 2026 entry predates
    // IANA's 2026 dates: those are data, not rules, and are not compared.
    const auto dynamic = [&](const char* zone, u32 year) {
        return binary(reg, kZones + std::wstring(zone, zone + std::strlen(zone)) + L"\\Dynamic DST",
                      std::to_wstring(year));
    };
    for (u32 year : {2006u, 2007u})
        EXPECT_EQ(dynamic("Mountain Standard Time", year),
                  recording.at("Mountain Standard Time").dynamic.at(std::to_string(year))) << year;
    for (u32 year : {2012u, 2013u, 2014u, 2015u, 2016u, 2017u, 2020u, 2021u, 2022u, 2023u, 2024u, 2025u})
        EXPECT_EQ(dynamic("Morocco Standard Time", year),
                  recording.at("Morocco Standard Time").dynamic.at(std::to_string(year))) << year;
    // A zone that never changed has no Dynamic DST (UTC: open=2).
    EXPECT_TRUE(reg.open_key(capsule::HKEY_LOCAL_MACHINE, kZones + L"UTC\\Dynamic DST", false).is_err());

    // TimeZoneInformation: every recorded value name, with its type.
    auto info = reg.open_key(capsule::HKEY_LOCAL_MACHINE,
                             L"SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation", false);
    ASSERT_TRUE(info.is_ok());
    const std::pair<const wchar_t*, capsule::RegType> names[] = {
        {L"Bias", capsule::RegType::Dword}, {L"DaylightBias", capsule::RegType::Dword},
        {L"DaylightName", capsule::RegType::Sz}, {L"DaylightStart", capsule::RegType::Binary},
        {L"DynamicDaylightTimeDisabled", capsule::RegType::Dword}, {L"StandardBias", capsule::RegType::Dword},
        {L"StandardName", capsule::RegType::Sz}, {L"StandardStart", capsule::RegType::Binary},
        {L"TimeZoneKeyName", capsule::RegType::Sz}, {L"ActiveTimeBias", capsule::RegType::Dword}};
    for (const auto& [name, type] : names) {
        auto v = reg.query_value(info.value(), name);
        ASSERT_TRUE(v.is_ok());
        EXPECT_EQ(v.value().type, type);
    }
    reg.close_key(info.value());

    // Republishing with the same IANA release does not rebuild the database.
    const auto again = std::chrono::steady_clock::now();
    winapi::publish_time_zone_registry(reg);
    const auto again_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - again).count();
    std::fprintf(stderr, "[tz] republish %lld ms\n", static_cast<long long>(again_ms));
    EXPECT_LT(again_ms, 50);
}
