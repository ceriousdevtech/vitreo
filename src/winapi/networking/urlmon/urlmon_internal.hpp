#pragma once
/// @file urlmon_internal.hpp
/// @brief UrlmonManager's IUri object table (shared by uri_com.cpp and the
///        translation unit that defines the manager's constructor).

#include "urlmon.hpp"
#include "uri_parse.hpp"

#include <mutex>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline urlmon {

struct UrlmonManager::UriTable {
    std::mutex mutex;
    struct Entry {
        u32 refs = 1;
        uri::Uri value;
    };
    std::unordered_map<GuestAddr, Entry> objects;
    std::vector<GuestAddr> free_slots;
};

}  // namespace vitreo::winapi::urlmon
