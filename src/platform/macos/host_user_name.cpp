// SPDX-License-Identifier: LGPL-2.1-only
/// @file host_user_name.cpp
/// @brief The guest account name from the Mac user (getpwuid_r).

#include "platform/host_user_name.hpp"

#include <pwd.h>
#include <unistd.h>

#include <cstdlib>
#include <vector>

namespace vitreo::platform {

namespace {

bool allowed_in_account_name(unsigned char c) {
    if (c < 0x20 || c >= 0x7F) return false;  // nonprintable, DEL, non-ASCII
    switch (c) {
    case '"': case '/': case '\\': case '[': case ']': case ':': case '|':
    case '<': case '>': case '+': case '=': case ';': case '?': case '*':
    case ',':
        return false;
    default:
        return true;
    }
}

std::string lookup_host_user_name() {
    long cap = ::sysconf(_SC_GETPW_R_SIZE_MAX);
    std::vector<char> buf(cap > 0 ? static_cast<std::size_t>(cap) : 4096);
    passwd entry{};
    passwd* found = nullptr;
    if (::getpwuid_r(::getuid(), &entry, buf.data(), buf.size(), &found) == 0 &&
        found != nullptr && found->pw_name != nullptr && found->pw_name[0] != '\0') {
        return found->pw_name;
    }
    if (const char* user = std::getenv("USER"); user != nullptr) return user;
    return {};
}

}  // namespace

std::string windows_account_name_from_host(std::string_view host_name) {
    std::string out;
    out.reserve(host_name.size());
    for (const char ch : host_name) {
        const auto c = static_cast<unsigned char>(ch);
        out.push_back(allowed_in_account_name(c) ? ch : '_');
    }
    if (out.size() > kMaxAccountNameLength) out.resize(kMaxAccountNameLength);
    while (!out.empty() && out.back() == '.') out.pop_back();
    if (out.empty()) out = "User";
    return out;
}

const std::string& host_user_name() {
    static const std::string name = windows_account_name_from_host(lookup_host_user_name());
    return name;
}

}  // namespace vitreo::platform
