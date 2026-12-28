// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_duplicate_handle_access.cpp
/// @brief What a DuplicateHandle that asks for its own access is granted, at
///        both bitnesses, against Windows' own output
///        (tools/oracle_probe/duplicate_handle_access_probe.c).

#include "advapi_thunk_harness.hpp"

#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace vitreo;
using namespace vitreo::winapi;

constexpr u32 kSynchronize = 0x00100000, kReadControl = 0x00020000, kWriteDac = 0x00040000,
              kWriteOwner = 0x00080000, kDelete = 0x00010000, kSystemSecurity = 0x01000000,
              kMaximumAllowed = 0x02000000;

using Bytes = std::vector<u8>;

Bytes sid(u8 authority, std::initializer_list<u32> subs) {
    Bytes s{1, static_cast<u8>(subs.size()), 0, 0, 0, 0, 0, authority};
    for (const u32 v : subs) {
        for (u32 i = 0; i < 4; ++i) s.push_back(static_cast<u8>(v >> (i * 8)));
    }
    return s;
}

Bytes ace(u8 type, u32 mask, const Bytes& who) {
    const u16 size = static_cast<u16>(8 + who.size());
    Bytes a{type, 0, static_cast<u8>(size), static_cast<u8>(size >> 8)};
    for (u32 i = 0; i < 4; ++i) a.push_back(static_cast<u8>(mask >> (i * 8)));
    a.insert(a.end(), who.begin(), who.end());
    return a;
}

Bytes acl(const std::vector<Bytes>& aces) {
    Bytes a(8, 0);
    for (const auto& one : aces) a.insert(a.end(), one.begin(), one.end());
    a[0] = 2;
    a[2] = static_cast<u8>(a.size());
    a[3] = static_cast<u8>(a.size() >> 8);
    a[4] = static_cast<u8>(aces.size());
    return a;
}

/// The security a creator passes, as kernel32 keeps it with the object.
object_access::Descriptor created_with(std::optional<Bytes> dacl) {
    object_access::Descriptor sd;
    sd.owner = SecurityStubs::synthetic_sid();
    sd.dacl = std::move(dacl);
    sd.supplied = true;
    return sd;
}

class DuplicateHandleAccess : public advapi_test::AdvapiThunkHarness {
protected:
    std::map<std::string, std::string> want;   ///< "tag/what" -> the rest of the line
    SyncEvent event, named_event;
    SyncMutex mutex;
    SyncSemaphore semaphore;
    FileMappingObject section, section_ro;
    int job{0}, thread{0}, port{0};

    void SetUp() override {
        AdvapiThunkHarness::SetUp();
        for (const auto& line : advapi_test::read_expected(
                 expected_file("duplicate_handle_access_probe").c_str())) {
            const usize slash = line.find('/');
            const usize colon = line.find(": ", slash == std::string::npos ? 0 : slash);
            if (slash != std::string::npos && colon != std::string::npos) {
                want[line.substr(0, colon)] = line.substr(colon + 2);
            }
        }
        ASSERT_GT(want.size(), 1000u);
        // The measured session held these two privileges enabled:
        // SeSecurityPrivilege and SeTakeOwnershipPrivilege.
        bool all_assigned = false;
        ASSERT_TRUE(stubs.adjust_token_privileges(process_token(), false, {{8, 2}, {9, 2}}, all_assigned));
        ASSERT_TRUE(all_assigned);
        section.protection = 0x04;
        section_ro.protection = 0x02;
        named_event.name = "dha_named_event";
        named_event.security = created_with(std::nullopt);
        named_event.security.supplied = false;
        named_event.security.dacl = acl({ace(0, 0x10000000, SecurityStubs::synthetic_sid())});
    }

    /// The probe's line for `desired` on `source`: "ok gle=dead granted=.." or
    /// "FAIL gle=.. out=null".
    std::string duplicate(Handle source, u32 desired) {
        u32 granted = 0xCCCCCCCC;
        const u32 error = object_security::duplicate_access(&stubs, handles, source, desired, granted);
        char text[64];
        if (error == 0) std::snprintf(text, sizeof text, "ok gle=dead granted=%08x", granted);
        else std::snprintf(text, sizeof text, "FAIL gle=%u out=null", error);
        return text;
    }

    void one(const std::string& tag, const char* what, Handle source, u32 desired) {
        const auto line = want.find(tag + "/" + what);
        ASSERT_NE(line, want.end()) << tag << "/" << what;
        EXPECT_EQ(duplicate(source, desired), line->second) << tag << "/" << what;
    }

    /// A handle to `source`'s object with the rights `access` only.
    Handle reduced(HandleType type, void* object, u32 access) {
        return handles.allocate(type, object, 0, access);
    }

    void battery(const std::string& tag, Handle source, Handle none, u32 all, u32 low, u32 other) {
        one(tag, "zero", source, 0);
        one(tag, "low", source, low);
        one(tag, "other", source, other);
        one(tag, "low+other", source, low | other);
        one(tag, "all", source, all);
        one(tag, "all+bogus", source, all | 0x8000u);
        one(tag, "upper-bogus", source, 0x00E00000u);
        one(tag, "read_control", source, kReadControl);
        one(tag, "write_dac", source, kWriteDac);
        one(tag, "write_owner", source, kWriteOwner);
        one(tag, "delete", source, kDelete);
        one(tag, "synchronize", source, kSynchronize);
        one(tag, "system_security", source, kSystemSecurity);
        one(tag, "maximum", source, kMaximumAllowed);
        one(tag, "generic_all", source, 0x10000000u);
        one(tag, "generic_read", source, 0x80000000u);
        one(tag, "generic_write", source, 0x40000000u);
        one(tag, "generic_execute", source, 0x20000000u);
        one(tag, "none->low", none, low);
        one(tag, "none->all", none, all);
    }

    void battery(const std::string& tag, HandleType type, void* object, u32 all, u32 low, u32 other) {
        battery(tag, reduced(type, object, low), reduced(type, object, 0), all, low, other);
    }

    /// Every access bit, alone and with a right the source holds. The probe
    /// leaves out the bits that are granted as asked.
    void bits(const std::string& tag, Handle source, u32 low) {
        for (const u32 with : {0u, low}) {
            for (u32 bit = 0; bit < 32; ++bit) {
                const u32 ask = (1u << bit) | with;
                char key[80], as_asked[32], got[32];
                std::snprintf(key, sizeof key, "%s/bit %08x", tag.c_str(), ask);
                std::snprintf(as_asked, sizeof as_asked, "granted=%08x", ask);
                const auto line = want.find(key);
                u32 granted = 0;
                const u32 error =
                    object_security::duplicate_access(&stubs, handles, source, ask, granted);
                if (error == 0) std::snprintf(got, sizeof got, "granted=%08x", granted);
                else std::snprintf(got, sizeof got, "FAIL gle=%u", error);
                EXPECT_EQ(got, line == want.end() ? std::string(as_asked) : line->second) << key;
            }
        }
    }

    Handle process_token() {
        const GuestAddr out = advapi_test::kData;
        EXPECT_EQ(call("OpenProcessToken", {is64 ? ~0ull : 0xFFFFFFFFull, 0xF01FF, out}), 1u);
        return static_cast<Handle>(read_ptr(out));
    }
    Handle token_with(Handle token, u32 access) {
        Handle out = 0;
        EXPECT_TRUE(stubs.duplicate_token_handle(token, access, 0, out));
        return out;
    }
};

TEST_P(DuplicateHandleAccess, UnnamedObjectsGrantEverything) {
    battery("event", HandleType::Event, &event, 0x1F0003, kSynchronize, 2);
    battery("mutex", HandleType::Mutex, &mutex, 0x1F0001, kSynchronize, 1);
    battery("semaphore", HandleType::Semaphore, &semaphore, 0x1F0003, kSynchronize, 2);
    battery("timer", HandleType::Event, &event, 0x1F0003, kSynchronize, 2);
    battery("iocp", HandleType::IoCompletionPort, &port, 0x1F0003, 1, 2);
    battery("section", HandleType::FileMapping, &section, 0xF001F, 4, 2);
    battery("section-ro", HandleType::FileMapping, &section_ro, 0xF001F, 4, 2);
}

TEST_P(DuplicateHandleAccess, ObjectsWithTheDefaultDescriptorGrantTheirRights) {
    battery("job", HandleType::Job, &job, 0x1F003F, 4, 1);
    battery("thread", HandleType::Thread, &thread, 0x1FFFFF, 0x0800, 2);
    const Handle token = process_token();
    battery("token-process", token_with(token, 8), token_with(token, 0), 0xF01FF, 8, 2);

    // DuplicateToken's handle has TOKEN_IMPERSONATE | TOKEN_QUERY; a duplicate
    // of it that asks for TOKEN_ALL_ACCESS is granted every right.
    const GuestAddr out = advapi_test::kData;
    ASSERT_EQ(call("DuplicateToken", {token, 2, out}), 1u);
    const Handle impersonation = static_cast<Handle>(read_ptr(out));
    EXPECT_EQ(handles.get_access(impersonation), 0xCu);
    one("token-imp", "direct-all", impersonation, 0xF01FF);
    battery("token-imp", token_with(impersonation, 8), token_with(impersonation, 0), 0xF01FF, 8, 4);
}

TEST_P(DuplicateHandleAccess, FilesAndPipesNeverGainRights) {
    int object = 0;
    battery("file", HandleType::File, &object, 0x1F01FF, 1, 2);
    battery("file-ro", HandleType::File, &object, 0x1F01FF, 1, 2);
    battery("pipe-read", HandleType::Pipe, &object, 0x1F01FF, 1, 2);
    battery("pipe-write", HandleType::Pipe, &object, 0x1F01FF, 2, 1);
    const Handle full = reduced(HandleType::File, &object, 0xC0000000u);
    one("file", "full->generic_read", full, 0x80000000u);
    one("file", "full->generic_write", full, 0x40000000u);
    one("file", "full->bogus-specific", full, 0x8000u);
}

TEST_P(DuplicateHandleAccess, EveryBit) {
    bits("event", reduced(HandleType::Event, &event, kSynchronize), kSynchronize);
    bits("mutex", reduced(HandleType::Mutex, &mutex, kSynchronize), kSynchronize);
    bits("semaphore", reduced(HandleType::Semaphore, &semaphore, kSynchronize), kSynchronize);
    bits("timer", reduced(HandleType::Event, &event, kSynchronize), kSynchronize);
    bits("job", reduced(HandleType::Job, &job, 4), 4);
    bits("iocp", reduced(HandleType::IoCompletionPort, &port, 1), 1);
    bits("section", reduced(HandleType::FileMapping, &section, 4), 4);
    bits("thread", reduced(HandleType::Thread, &thread, 0x800), 0x800);
    bits("token", token_with(process_token(), 8), 8);
    int object = 0;
    bits("file", reduced(HandleType::File, &object, 1), 1);
    SyncEvent null_dacl, wide, empty;
    null_dacl.security = created_with(std::nullopt);
    wide.security = created_with(acl({ace(0, 0x00FFFFFF, sid(1, {0}))}));
    empty.security = created_with(acl({}));
    bits("event-null-dacl", reduced(HandleType::Event, &null_dacl, kSynchronize), kSynchronize);
    bits("event-wide-dacl", reduced(HandleType::Event, &wide, kSynchronize), kSynchronize);
    bits("event-empty-dacl", reduced(HandleType::Event, &empty, kSynchronize), kSynchronize);
}

TEST_P(DuplicateHandleAccess, TheCreatorsDaclDecides) {
    const Bytes world = sid(1, {0}), system = sid(5, {18}), owner_rights = sid(3, {4});
    const std::pair<const char*, std::optional<Bytes>> rows[] = {
        {"null-dacl", std::nullopt},
        {"empty-dacl", acl({})},
        {"everyone-sync", acl({ace(0, 0x100000, world)})},
        {"everyone-all", acl({ace(0, 0x1F0003, world)})},
        {"everyone-modify", acl({ace(0, 0x100002, world)})},
        {"owner-rights-none", acl({ace(0, 0x100000, owner_rights), ace(0, 0x100000, world)})},
        {"deny-modify", acl({ace(1, 0x2, world), ace(0, 0x1F0003, world)})},
        {"system-only", acl({ace(0, 0x1F0003, system)})},
    };
    for (const auto& [name, dacl] : rows) {
        SyncEvent object;
        object.security = created_with(dacl);
        const std::string tag = std::string("event[") + name + "]";
        const Handle source = reduced(HandleType::Event, &object, kSynchronize);
        one(tag, "low", source, kSynchronize);
        one(tag, "modify", source, 2);
        one(tag, "read_control", source, kReadControl);
        one(tag, "write_dac", source, kWriteDac);
        one(tag, "delete", source, kDelete);
        one(tag, "all", source, 0x1F0003);
        one(tag, "maximum", source, kMaximumAllowed);
        // Windows leaves WRITE_DAC out of the creator's handle when an
        // owner-rights ACE does not grant it; Vitreo's creator gets it all.
        const Handle full = reduced(HandleType::Event, &object,
                                    dacl == rows[5].second ? 0x1B0003u : 0x1F0003u);
        one(tag, "full->all", full, 0x1F0003);
        one(tag, "full->generic_all", full, 0x10000000u);
        (void)handles.close(source);
        (void)handles.close(full);
    }
}

TEST_P(DuplicateHandleAccess, ObjectsCreatedWithAnEmptyDaclRefuseMore) {
    for (const bool named : {false, true}) {
        const auto sd = created_with(acl({}));
        SyncEvent e;
        SyncMutex x;
        SyncSemaphore s;
        FileMappingObject f;
        e.security = x.security = s.security = f.security = sd;
        f.protection = 0x04;
        if (named) e.name = x.name = s.name = f.name = "dha";
        int j = 0;
        const auto denied = [&](const char* type, HandleType kind, void* object, u32 low, u32 other) {
            const std::string tag = std::string("denied[") + type + (named ? "-named]" : "]");
            const Handle full = handles.allocate(kind, object);
            const Handle source = reduced(kind, object, low);
            if (kind == HandleType::Job) object_security::adopt(stubs, full, sd);
            one(tag, "low", source, low);
            one(tag, "other", source, other);
            one(tag, "read_control", source, kReadControl);
            one(tag, "full->other", full, other);
            (void)handles.close(source);
            (void)handles.close(full);
        };
        denied("event", HandleType::Event, &e, kSynchronize, 2);
        denied("mutex", HandleType::Mutex, &x, kSynchronize, 1);
        denied("semaphore", HandleType::Semaphore, &s, kSynchronize, 2);
        denied("section", HandleType::FileMapping, &f, 5, 2);
        denied("job", HandleType::Job, &j, 4, 1);
        object_security::forget(&j);
    }
    const Handle source = reduced(HandleType::Event, &named_event, kSynchronize);
    one("event-named", "all", source, 0x1F0003);
    one("event-named", "write_dac", source, kWriteDac);
    one("event-named", "system_security", source, kSystemSecurity);
}

TEST_P(DuplicateHandleAccess, PseudoHandlesAndImpliedRights) {
    const Handle process = 0xFFFFFFFFu, self = 0xFFFFFFFEu;
    for (const auto& [what, desired] : std::initializer_list<std::pair<const char*, u32>>{
             {"query", 0x400}, {"all", 0x1FFFFF}, {"generic_all", 0x10000000}, {"zero", 0},
             {"bogus", 0x00200000}, {"system_security", kSystemSecurity}}) {
        one("pseudo-process", what, process, desired);
    }
    for (const auto& [what, desired] : std::initializer_list<std::pair<const char*, u32>>{
             {"query", 0x40}, {"all", 0x1FFFFF}, {"zero", 0}, {"bogus", 0x00200000}}) {
        one("pseudo-thread", what, self, desired);
    }
    const Handle full = handles.allocate(HandleType::Thread, &thread);
    one("thread", "full->suspend", full, 0x2);
    one("thread", "full->set-info", full, 0x20);
    one("thread", "full->query-info", full, 0x40);
}

/// Every combination of the fourteen specific rights, against the hash of what
/// Windows granted for each (process_implied_rights_probe).
TEST_P(DuplicateHandleAccess, EveryCombinationOfProcessAndThreadRights) {
    const auto lines = advapi_test::read_expected("process_implied_rights_probe.expected");
    ASSERT_FALSE(lines.empty());
    for (const auto& [kind, source] : std::initializer_list<std::pair<std::string, Handle>>{
             {"process", 0xFFFFFFFFu}, {"thread", 0xFFFFFFFEu}}) {
        u32 hash = 2166136261u;
        for (u32 mask = 0; mask < 1u << 14; ++mask) {
            u32 granted = 0xCCCCCCCC;
            ASSERT_EQ(object_security::duplicate_access(&stubs, handles, source, mask, granted), 0u);
            for (u32 b = 0; b < 4; ++b) hash = (hash ^ (granted >> (b * 8) & 0xFF)) * 16777619u;
            char text[64];
            std::snprintf(text, sizeof text, "%08x: %08x", mask, granted);
            for (const auto& line : lines) {
                if (line.starts_with(kind + " one " + std::string(text, 9)) ||
                    line.starts_with(kind + " together " + std::string(text, 9))) {
                    EXPECT_TRUE(line.ends_with(text)) << line << " got " << text;
                }
            }
        }
        char text[32];
        std::snprintf(text, sizeof text, " hash: %08x", hash);
        EXPECT_NE(std::find(lines.begin(), lines.end(), kind + text), lines.end()) << kind << text;
    }
}

/// The rights a new handle reports, by page protection.
TEST_P(DuplicateHandleAccess, HeldRights) {
    for (const auto& [protection, rights] : std::initializer_list<std::pair<u32, u32>>{
             {0x02, 0xF0005}, {0x04, 0xF0007}, {0x08, 0xF0005}, {0x20, 0xF000D},
             {0x40, 0xF000F}, {0x80, 0xF000D}}) {
        FileMappingObject object;
        object.protection = protection;
        const Handle h = handles.allocate(HandleType::FileMapping, &object);
        EXPECT_EQ(object_security::held_rights(handles, h), rights) << protection;
        (void)handles.close(h);
    }
    EXPECT_EQ(object_security::held_rights(handles, handles.allocate(HandleType::Event, &event)),
              0x1F0003u);
    EXPECT_EQ(object_security::held_rights(handles, handles.allocate(HandleType::Mutex, &mutex)),
              0x1F0001u);
    EXPECT_EQ(object_security::held_rights(handles, 0xFFFFFFFFu), 0x1FFFFFu);
}

/// A handle that travels to another process takes its object's descriptor
/// along, and an object only reached by name does not grant more blindly.
TEST_P(DuplicateHandleAccess, DescriptorTravelsAsText) {
    object_access::Descriptor sd = created_with(acl({ace(0, 0x100002, sid(1, {0}))}));
    sd.has_label = true;
    sd.label_rid = 0x1000;
    sd.label_policy = 1;
    object_access::Descriptor back;
    ASSERT_TRUE(object_access::descriptor_from_text(object_access::descriptor_text(sd), back));
    EXPECT_EQ(back.owner, sd.owner);
    EXPECT_EQ(back.dacl, sd.dacl);
    EXPECT_TRUE(back.supplied);
    EXPECT_TRUE(back.has_label);
    EXPECT_EQ(back.label_rid, 0x1000u);
    EXPECT_EQ(back.label_policy, 1u);
    EXPECT_FALSE(back.unknown);
    EXPECT_EQ(object_access::descriptor_text({}), "");
    object_access::Descriptor none;
    EXPECT_TRUE(object_access::descriptor_from_text("", none));
    EXPECT_FALSE(none.supplied);
    EXPECT_FALSE(object_access::descriptor_from_text("0", none));
    EXPECT_FALSE(object_access::descriptor_from_text("zz", none));

    SyncEvent foreign;
    foreign.name = "dha_foreign";
    foreign.security.unknown = true;
    const Handle source = reduced(HandleType::Event, &foreign, kSynchronize);
    EXPECT_EQ(duplicate(source, kSynchronize), "ok gle=dead granted=00100000");
    EXPECT_EQ(duplicate(source, 0x1F0003), "FAIL gle=5 out=null");
}

INSTANTIATE_TEST_SUITE_P(Bitness, DuplicateHandleAccess, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
