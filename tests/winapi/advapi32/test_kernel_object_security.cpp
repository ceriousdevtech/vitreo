// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_kernel_object_security.cpp
/// @brief GetKernelObjectSecurity / SetKernelObjectSecurity at both
///        bitnesses against Windows' own output
///        (tools/oracle_probe/kernel_object_security_probe.c): the tests
///        repeat the probe's calls and compare its lines.

#include "advapi_thunk_harness.hpp"

#include "ipc/process_handle.hpp"
#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"

#include <array>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

using namespace vitreo;
using namespace vitreo::winapi;

using Bytes = std::vector<u8>;

constexpr u32 kOwner = 1, kGroup = 2, kDacl = 4, kSacl = 8, kLabel = 0x10;
constexpr u16 kDaclPresent = 0x0004, kSaclPresent = 0x0010;
constexpr u32 kLow = 0x1000, kMedium = 0x2000, kHigh = 0x3000, kSystem = 0x4000;
constexpr u32 kSynchronize = 0x00100000, kReadControl = 0x00020000, kWriteDac = 0x00040000,
              kWriteOwner = 0x00080000;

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

/// An ACL with free space behind its ACEs, as InitializeAcl leaves it.
Bytes acl(const std::vector<Bytes>& aces) {
    Bytes a(8, 0);
    for (const auto& one : aces) a.insert(a.end(), one.begin(), one.end());
    a.resize(a.size() + 24, 0);
    a[0] = 2;
    a[2] = static_cast<u8>(a.size());
    a[3] = static_cast<u8>(a.size() >> 8);
    a[4] = static_cast<u8>(aces.size());
    return a;
}

Bytes label(u32 rid, u32 policy) { return acl({ace(0x11, policy, sid(16, {rid}))}); }

/// A descriptor as a program builds it in memory.
struct Descriptor {
    u8 revision{1};
    u16 control{0};
    Bytes owner, group;
    std::optional<Bytes> dacl, sacl;   ///< empty Bytes: present, NULL
};

class KernelObjectSecurity : public advapi_test::AdvapiThunkHarness {
protected:
    std::map<std::string, std::string> want;
    SyncEvent event;
    Handle ev{0};
    GuestAddr next{0};
    const Bytes world = sid(1, {0});
    Bytes user;

    Descriptor low, medium, plain_dacl, empty, null_dacl, owner;

    void SetUp() override {
        AdvapiThunkHarness::SetUp();
        for (const auto& line : advapi_test::read_expected(
                 expected_file("kernel_object_security_probe").c_str())) {
            const usize at = line.find(' ');
            const usize info = line.find("info=");
            if (at == std::string::npos || info == std::string::npos) continue;
            const bool is_set = line.find(" set: ") != std::string::npos;
            want[(is_set ? "set " : "get ") + line.substr(0, at)] = line.substr(info);
        }
        ASSERT_GT(want.size(), 200u);
        user = SecurityStubs::synthetic_sid();
        event.name = "VitreoKosProbe";
        ev = handles.allocate(HandleType::Event, &event);

        low.sacl = label(kLow, 1);
        medium.sacl = label(kMedium, 3);
        plain_dacl.dacl = acl({ace(0, 0x00100002, world), ace(0, 0x10000000, user)});
        null_dacl.dacl = Bytes{};
        owner.owner = user;
        owner.group = user;
    }

    GuestAddr put(const Bytes& bytes) {
        const GuestAddr at = advapi_test::kData + 0x1000 + next;
        next = (next + bytes.size() + 15) & ~GuestAddr{15};
        EXPECT_LT(next, 0x30000u);
        EXPECT_TRUE(memory.write_bytes(at, bytes.data(), bytes.size()).is_ok());
        return at;
    }

    u16 control_of(const Descriptor& d) const {
        return static_cast<u16>(d.control | (d.dacl ? kDaclPresent : 0) |
                                (d.sacl ? kSaclPresent : 0));
    }

    /// SECURITY_DESCRIPTOR with pointers (InitializeSecurityDescriptor form).
    GuestAddr absolute(const Descriptor& d) {
        const u32 p = is64 ? 8 : 4;
        const GuestAddr at = put(Bytes(p + 4 * p, 0));
        (void)memory.write_u8(at, d.revision);
        (void)memory.write_u16(at + 2, control_of(d));
        if (!d.owner.empty()) write_ptr(at + p, put(d.owner));
        if (!d.group.empty()) write_ptr(at + 2 * p, put(d.group));
        if (d.sacl && !d.sacl->empty()) write_ptr(at + 3 * p, put(*d.sacl));
        if (d.dacl && !d.dacl->empty()) write_ptr(at + 4 * p, put(*d.dacl));
        return at;
    }

    /// The same as MakeSelfRelativeSD writes it.
    GuestAddr relative(const Descriptor& d) {
        Bytes sd(20, 0);
        sd[0] = 1;
        const u16 control = static_cast<u16>(control_of(d) | 0x8000);
        sd[2] = static_cast<u8>(control);
        sd[3] = static_cast<u8>(control >> 8);
        auto part = [&](usize at, const Bytes& bytes) {
            if (bytes.empty()) return;
            const u32 offset = static_cast<u32>(sd.size());
            std::memcpy(sd.data() + at, &offset, 4);
            sd.insert(sd.end(), bytes.begin(), bytes.end());
        };
        part(4, d.owner);
        part(8, d.group);
        part(12, d.sacl.value_or(Bytes{}));
        part(16, d.dacl.value_or(Bytes{}));
        return put(sd);
    }

    std::string sid_text(GuestAddr at) {
        Bytes bytes(8 + 4 * memory.read_u8(at + 1).value());
        (void)memory.read_bytes(at, bytes.data(), bytes.size());
        if (bytes == user) return "USER";
        std::string s = "S-1-" + std::to_string(bytes[7]);
        for (usize i = 8; i < bytes.size(); i += 4) {
            u32 v = 0;
            std::memcpy(&v, bytes.data() + i, 4);
            s += "-" + std::to_string(v);
        }
        return s;
    }

    std::string acl_text(const char* name, bool present, u32 offset, GuestAddr sd) {
        std::string out = std::string(" ") + name + "=";
        if (!present) return out + "absent";
        if (offset == 0) return out + "null";
        GuestAddr at = sd + offset;
        out += "rev" + std::to_string(memory.read_u8(at).value()) + "[";
        const u16 count = memory.read_u16(at + 4).value();
        at += 8;
        for (u16 i = 0; i < count; ++i) {
            char head[40];
            std::snprintf(head, sizeof head, "%s%02x/%02x/%08x/", i ? " " : "",
                          memory.read_u8(at).value(), memory.read_u8(at + 1).value(),
                          memory.read_u32(at + 4).value());
            out += head + sid_text(at + 8);
            at += memory.read_u16(at + 2).value();
        }
        return out + "]";
    }

    /// One line of the probe's get(), from "info=" on.
    std::string get_line(u64 h, u32 info) {
        const GuestAddr needed = advapi_test::kData, sd = advapi_test::kData + 0x100;
        char text[200];
        (void)memory.write_u32(needed, 0x77777777);
        set_last_error(4321);
        const u64 r0 = call("GetKernelObjectSecurity", {h, info, 0, 0, needed});
        const u32 g0 = get_last_error();
        const u32 need0 = memory.read_u32(needed).value();
        (void)memory.write_u32(needed, 0x77777777);
        set_last_error(4321);
        const u64 r = call("GetKernelObjectSecurity", {h, info, sd, 0xE00, needed});
        const u32 g = get_last_error();
        const u32 need = memory.read_u32(needed).value();
        std::snprintf(text, sizeof text, "info=%08x size: %llu/%u full: %llu/%u", info,
                      static_cast<unsigned long long>(r0), g0, static_cast<unsigned long long>(r), g);
        std::string out = text;
        if (r == 0) {
            std::snprintf(text, sizeof text, " need0=%x need=%x", need0, need);
            return out + text;
        }
        const u16 control = memory.read_u16(sd + 2).value();
        std::snprintf(text, sizeof text, " same_need=%d control=%04x", need == need0, control);
        out += text;
        const u32 o = memory.read_u32(sd + 4).value(), g2 = memory.read_u32(sd + 8).value();
        out += " owner=" + (o ? sid_text(sd + o) : "none");
        out += " group=" + (g2 ? sid_text(sd + g2) : "none");
        out += acl_text("dacl", control & kDaclPresent, memory.read_u32(sd + 16).value(), sd);
        out += acl_text("sacl", control & kSaclPresent, memory.read_u32(sd + 12).value(), sd);
        return out;
    }

    std::string set_line(u64 h, u32 info, GuestAddr sd) {
        char text[100];
        set_last_error(4321);
        const u64 r = call("SetKernelObjectSecurity", {h, info, sd});
        std::snprintf(text, sizeof text, "info=%08x set: %llu/%u", info,
                      static_cast<unsigned long long>(r), get_last_error());
        return text;
    }

    void get(const char* name, u64 h, u32 info) {
        ASSERT_EQ(want.count(std::string("get ") + name), 1u) << name;
        EXPECT_EQ(get_line(h, info), want[std::string("get ") + name]) << name;
    }
    void set(const char* name, u64 h, u32 info, GuestAddr sd) {
        ASSERT_EQ(want.count(std::string("set ") + name), 1u) << name;
        EXPECT_EQ(set_line(h, info, sd), want[std::string("set ") + name]) << name;
    }
    void set(const char* name, u64 h, u32 info, const Descriptor& d) {
        set(name, h, info, absolute(d));
    }

    Handle token() {
        Handle source = 0, copy = 0;
        u32 error = 0;
        EXPECT_TRUE(stubs.open_process_token(0xFFFFFFFFu, HandleAccess::All, source, error));
        EXPECT_EQ(stubs.duplicate_token_ex(source, 0x000F01FF, 2, 1, copy, false), 0u);
        return copy;
    }
};

TEST_P(KernelObjectSecurity, ATokenTakesALabelFromAnAbsoluteDescriptor) {
    const Handle t = token(), other = token();
    get("token_label", t, kLabel);
    set("token_label_low_absolute", t, kLabel, low);
    get("token_after_low", t, kLabel);
    get("token_label", other, kLabel);   // another token is another object
    set("token_label_med_relative", t, kLabel, relative(medium));
    get("token_after_med", t, kLabel);
    set("token_dacl_absolute", t, kDacl, plain_dacl);
    EXPECT_NE(get_line(t, kDacl).find("dacl=rev2[00/00/00000002/S-1-1-0 00/00/000f01ff/USER]"),
              std::string::npos);   // token_after_dacl
    Descriptor null_sacl;
    null_sacl.sacl = Bytes{};
    set("token_nullsacl_label", t, kLabel, null_sacl);
    get("token_after_nullsacl", t, kLabel);

    // The label belongs to the token object, whichever handle names it, and
    // a token made from it starts with its own default.
    Handle same = 0, copy = 0;
    set("token_label_low_absolute", t, kLabel, low);
    ASSERT_TRUE(stubs.duplicate_token_handle(t, 0x000F01FF, 0, same));
    get("token_after_low", same, kLabel);
    ASSERT_EQ(stubs.duplicate_token_ex(t, 0x000F01FF, 2, 1, copy, false), 0u);
    get("token_label", copy, kLabel);
}

TEST_P(KernelObjectSecurity, ANamedEventKeepsWhatIsSet) {
    get("event_label", ev, kLabel);
    get("event_zero", ev, 0);
    get("event_sacl", ev, kSacl);
    set("event_label_low_absolute", ev, kLabel, low);
    get("event_after_low", ev, kLabel);
    set("event_dacl_absolute", ev, kDacl, plain_dacl);
    get("event_after_protected", ev, kDacl);   // the same ACL and control
    set("event_dacl_relative", ev, kDacl, relative(plain_dacl));
    set("event_dacl_protected", ev, kDacl | 0x80000000u, plain_dacl);
    get("event_after_protected", ev, kDacl);
    set("event_dacl_unprotected", ev, kDacl | 0x20000000u, plain_dacl);
    get("event_after_unprotected", ev, kDacl);
    set("event_dacl_not_in_sd", ev, kDacl, empty);
    get("event_after_not_in_sd", ev, kDacl);
    set("event_dacl_null", ev, kDacl, null_dacl);
    get("event_after_null", ev, kDacl);
    set("event_owner_group", ev, kOwner | kGroup, owner);
    get("event_after_owner_group", ev, kOwner | kGroup | kDacl);
    set("event_owner_missing", ev, kOwner, empty);
    set("event_group_missing", ev, kGroup, empty);
    set("event_label_not_in_sd", ev, kLabel, empty);
    get("event_after_label_not_in_sd", ev, kLabel);
    set("event_label_with_dacl_sd", ev, kLabel, plain_dacl);
    set("event_dacl_with_label_sd", ev, kDacl, low);
    get("event_after_mixed", ev, kDacl | kLabel);
    set("event_sacl", ev, kSacl, low);
    set("event_zero_info", ev, 0, plain_dacl);
    set("event_zero_info_null_sd", ev, 0, GuestAddr{0});
    set("event_unknown_info", ev, 0x400, plain_dacl);
    set("event_null_sd", ev, kDacl, GuestAddr{0});
}

TEST_P(KernelObjectSecurity, TheDescriptorsControlBitsAndListsAreChecked) {
    Descriptor d = plain_dacl;
    d.control = 0x1000;
    set("sd_protected", ev, kDacl, d);
    get("sd_protected_after", ev, kDacl);
    set("sd_unprotected", ev, kDacl, plain_dacl);
    get("sd_unprotected_after", ev, kDacl);
    d.control = 0x0400 | 0x0100;
    set("sd_auto_inherited", ev, kDacl, d);
    get("sd_auto_inherited_after", ev, kDacl);
    d.control = 0x0400;
    set("sd_auto_inherited_noreq", ev, kDacl, d);
    get("sd_auto_inherited_noreq_after", ev, kDacl);

    d = plain_dacl;
    d.revision = 2;
    set("event_revision_2", ev, kDacl, d);
    d.revision = 1;
    d.dacl = Bytes{2, 0, 4, 0, 0, 0, 0, 0};
    set("event_acl_size_4", ev, kDacl, d);
    d.dacl = Bytes{9, 0, 8, 0, 0, 0, 0, 0};
    set("event_acl_revision_9", ev, kDacl, d);
    d.dacl = Bytes{2, 0, 8, 0, 1, 0, 0, 0};
    set("event_ace_past_end", ev, kDacl, d);
}

TEST_P(KernelObjectSecurity, LabelsAreCheckedAgainstTheCaller) {
    Descriptor d;
    d.sacl = label(kSystem, 1);
    set("label_above_caller", ev, kLabel, d);
    d.sacl = label(kHigh, 1);
    set("label_of_caller", ev, kLabel, d);
    d.sacl = label(kLow, 0xFF);
    set("label_mask_ff", ev, kLabel, d);
    get("label_mask_ff_after", ev, kLabel);
    d.sacl = acl({ace(0x11, 1, sid(16, {kLow})), ace(0x11, 2, sid(16, {kLow}))});
    set("label_two_aces", ev, kLabel, d);
    get("label_two_aces_after", ev, kLabel);
    d.sacl = acl({ace(2, 1, world)});
    set("label_info_audit_ace", ev, kLabel, d);
    get("label_info_audit_ace_after", ev, kLabel);
    d.sacl = acl({ace(0, 1, world)});
    set("label_info_allow_ace", ev, kLabel, d);
    d.sacl = acl({ace(0x11, 1, world)});
    set("label_sid_not_label", ev, kLabel, d);
    get("label_sid_not_label_after", ev, kLabel);
}

TEST_P(KernelObjectSecurity, EachComponentNeedsItsAccessRight) {
    set("event_dacl_null", ev, kDacl, null_dacl);
    set("event_label_not_in_sd", ev, kLabel, empty);
    const std::pair<const char*, u32> rights[] = {{"synchronize", kSynchronize},
                                                  {"read_control", kReadControl},
                                                  {"write_dac", kWriteDac},
                                                  {"write_owner", kWriteOwner}};
    for (const auto& [name, access] : rights) {
        const Handle h = handles.allocate(HandleType::Event, &event, 0, access);
        const std::string n = name;
        get((n + "_get_dacl").c_str(), h, kDacl);
        get((n + "_get_label").c_str(), h, kLabel);
        set((n + "_set_dacl").c_str(), h, kDacl, null_dacl);
        if (access != kWriteOwner) set((n + "_set_label").c_str(), h, kLabel, low);
        set((n + "_set_group").c_str(), h, kGroup, owner);
        set((n + "_set_zero").c_str(), h, 0, owner);
        if (access == kWriteOwner) set((n + "_set_label").c_str(), h, kLabel, low);
        (void)handles.close(h);
    }
}

TEST_P(KernelObjectSecurity, OnlyNamedObjectsHaveADescriptor) {
    SyncEvent unnamed;
    const Handle h = handles.allocate(HandleType::Event, &unnamed);
    get("unnamed_ogd", h, kOwner | kGroup | kDacl);
    get("unnamed_label", h, kLabel);
    set("unnamed_dacl", h, kDacl, plain_dacl);
    set("unnamed_label_low", h, kLabel, low);
    FileMappingObject section, named_section;
    named_section.name = "VitreoKosSection";
    const Handle hs = handles.allocate(HandleType::FileMapping, &section);
    get("unnamed_section_ogd", hs, kOwner | kGroup | kDacl);
    set("unnamed_section_label", hs, kLabel, low);
    const Handle hn = handles.allocate(HandleType::FileMapping, &named_section);
    get("section_named_label", hn, kLabel);
    set("section_named_set_label", hn, kLabel, low);
    get("section_named_after_label", hn, kLabel);
    set("section_named_set_dacl", hn, kDacl, plain_dacl);
    get("section_named_after_dacl", hn, kDacl);
    const Handle port = handles.allocate(HandleType::IoCompletionPort, nullptr);
    get("iocp_unnamed_label", port, kLabel);
    set("iocp_unnamed_set_dacl", port, kDacl, plain_dacl);

    // Jobs always have one, and it goes with the job.
    int job = 0;
    Handle hj = handles.allocate(HandleType::Job, &job);
    get("job_unnamed_label", hj, kLabel);
    set("job_unnamed_set_label", hj, kLabel, low);
    get("job_unnamed_after_label", hj, kLabel);
    set("job_unnamed_set_dacl", hj, kDacl, plain_dacl);
    get("job_unnamed_after_dacl", hj, kDacl);
    (void)handles.close(hj);
    object_security::forget(&job);
    hj = handles.allocate(HandleType::Job, &job);   // a later job at the same address
    get("job_unnamed_label", hj, kLabel);
    (void)handles.close(hj);
}

TEST_P(KernelObjectSecurity, ProcessHandlesAndThePseudoHandleAreOneObject) {
    ipc::ProcessObject self;
    self.pid = ::getpid();
    const Handle process = handles.allocate(HandleType::Process, &self);
    constexpr u64 kCurrentProcess = 0xFFFFFFFFu, kCurrentThread = 0xFFFFFFFEu;
    get("process_label", process, kLabel);
    get("process_pseudo_label", kCurrentProcess, kLabel);
    set("process_dacl", process, kDacl, plain_dacl);
    get("process_pseudo_after_dacl", kCurrentProcess, kDacl);
    set("process_pseudo_label_med", kCurrentProcess, kLabel, medium);
    get("process_after_label_med", process, kLabel);
    get("thread_label", kCurrentThread, kLabel);
    set("thread_label_med", kCurrentThread, kLabel, medium);
    get("thread_pseudo_after_label", kCurrentThread, kLabel);
}

TEST_P(KernelObjectSecurity, GenericRightsAreStoredMappedToTheType) {
    Descriptor g;
    g.dacl = acl({ace(0, 0x10000000, world), ace(0, 0x80000000, world),
                  ace(0, 0x40000000, world), ace(0, 0x20000000, world)});
    SyncMutex mutex;
    mutex.name = "VitreoKosMutex2";
    SyncSemaphore semaphore;
    semaphore.name = "VitreoKosSem2";
    FileMappingObject section;
    section.name = "VitreoKosSection2";
    int job = 0, pipe = 0;
    const std::pair<const char*, u64> all[] = {
        {"generic_event", ev},
        {"generic_timer", ev},
        {"generic_mutex", handles.allocate(HandleType::Mutex, &mutex)},
        {"generic_semaphore", handles.allocate(HandleType::Semaphore, &semaphore)},
        {"generic_section", handles.allocate(HandleType::FileMapping, &section)},
        {"generic_job", handles.allocate(HandleType::Job, &job)},
        {"generic_token", token()},
        {"generic_thread", 0xFFFFFFFEu},
        {"generic_process", 0xFFFFFFFFu},
        {"generic_pipe", handles.allocate(HandleType::Pipe, &pipe)}};
    for (const auto& [name, h] : all) {
        set(name, h, kDacl, g);
        get(name, h, kDacl);
    }
}

TEST_P(KernelObjectSecurity, FailuresComeInWindowsOrder) {
    constexpr u64 kBad = 0x7654;
    set("handle_null", 0, kDacl, plain_dacl);
    set("handle_bad", kBad, kDacl, plain_dacl);
    set("handle_null_sd_null", 0, kDacl, GuestAddr{0});
    get("get_handle_null", 0, kDacl);
    get("get_handle_bad", kBad, kDacl);
    SyncEvent unnamed;
    const Handle no_name = handles.allocate(HandleType::Event, &unnamed);
    const Handle sync = handles.allocate(HandleType::Event, &event, 0, kSynchronize);
    Descriptor bad = plain_dacl, high;
    bad.revision = 2;
    high.sacl = label(kSystem, 1);
    set("order_bad_handle_bad_sd", kBad, kDacl, bad);
    set("order_no_access_bad_sd", sync, kDacl, bad);
    set("order_no_access_null_sd", sync, kDacl, GuestAddr{0});
    set("order_unnamed_bad_sd", no_name, kDacl, bad);
    set("order_unnamed_missing_owner", no_name, kOwner, empty);
    set("order_unnamed_high_label", no_name, kLabel, high);
    set("order_unnamed_zero_info", no_name, 0, plain_dacl);
    set("order_zero_info_bad_sd", ev, 0, bad);

    // get_short_buffer, get_null_needed, get_null_buffer,
    // order_get_null_needed_big_buffer, order_get_bad_handle_null_buffer,
    // pipe_need_full.
    set("event_dacl_null", ev, kDacl, null_dacl);
    const GuestAddr needed = advapi_test::kData, sd = advapi_test::kData + 0x100;
    auto raw = [&](u64 h, u32 info, u64 buffer, u32 length, u64 need_at) {
        (void)memory.write_u32(needed, 0x7777);
        set_last_error(4321);
        const u64 r = call("GetKernelObjectSecurity", {h, info, buffer, length, need_at});
        return std::array<u64, 3>{r, get_last_error(), memory.read_u32(needed).value()};
    };
    using Answer = std::array<u64, 3>;
    EXPECT_EQ(raw(ev, kDacl, sd, 8, needed), (Answer{0, 122, 20}));
    EXPECT_EQ(raw(ev, kDacl, 0, 0, 0), (Answer{0, 998, 0x7777}));
    EXPECT_EQ(raw(ev, kDacl, 0, 4096, needed), (Answer{0, 998, 0x7777}));
    EXPECT_EQ(raw(ev, kDacl, sd, 512, 0), (Answer{0, 998, 0x7777}));
    EXPECT_EQ(raw(kBad, kDacl, 0, 64, needed), (Answer{0, 998, 0x7777}));
    int pipe = 0;
    const Handle hp = handles.allocate(HandleType::Pipe, &pipe);
    EXPECT_EQ(raw(hp, kLabel, 0, 0, needed), (Answer{0, 122, 20}));
    EXPECT_EQ(raw(hp, kLabel, sd, 512, needed), (Answer{1, 4321, 0}));
}

INSTANTIATE_TEST_SUITE_P(Bitness, KernelObjectSecurity, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
