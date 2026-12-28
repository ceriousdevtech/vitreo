/// @file user_preferences.cpp
/// @brief Reads and writes ~/.vitreo/preferences. See user_preferences.hpp.

#include "windowing/cocoa/user_preferences.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>

namespace vitreo::windowing {

namespace {

std::string g_program;

/// @p key for the running program; empty when none is known.
std::string program_key(const std::string& key) {
    return g_program.empty() ? std::string() : key + ':' + g_program;
}

std::string preferences_path() {
    const char* home = std::getenv("HOME");
    return home != nullptr ? std::string(home) + "/.vitreo/preferences" : std::string();
}

std::map<std::string, std::string> read_preferences() {
    std::map<std::string, std::string> values;
    const std::string path = preferences_path();
    if (path.empty()) return values;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos || line.empty() || line[0] == '#') continue;
        values[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return values;
}

}  // namespace

std::string preference(const std::string& key) {
    const auto values = read_preferences();
    const auto it = values.find(key);
    return it != values.end() ? it->second : std::string();
}

void set_preference(const std::string& key, const std::string& value) {
    const std::string path = preferences_path();
    if (path.empty()) return;
    auto values = read_preferences();
    values[key] = value;
    const std::string dir = path.substr(0, path.rfind('/'));
    ::mkdir(dir.c_str(), 0755);
    const std::string temp = path + ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        for (const auto& [name, kept] : values) out << name << '=' << kept << '\n';
        if (!out) return;
    }
    std::rename(temp.c_str(), path.c_str());
}

void set_preference_program(const std::string& path) {
    std::string name = path.substr(path.find_last_of("\\/") + 1);
    std::ranges::transform(name, name.begin(), [](char c) {
        if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
        // What would end the key or the line.
        return c == '=' || c == '\n' || c == '\r' ? '_' : c;
    });
    g_program = std::move(name);
}

std::string program_preference(const std::string& key) {
    const std::string own = program_key(key);
    return own.empty() ? std::string() : preference(own);
}

void set_program_preference(const std::string& key, const std::string& value) {
    if (const std::string own = program_key(key); !own.empty()) set_preference(own, value);
}

}  // namespace vitreo::windowing
