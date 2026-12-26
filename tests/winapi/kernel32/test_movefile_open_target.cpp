/// @file test_movefile_open_target.cpp
/// @brief MoveFileExW(MOVEFILE_REPLACE_EXISTING) while another handle holds
///        the destination or the source open.
///
/// Expected values: tools/oracle_probe/movefile_open_target_probe.expected
/// (Windows 11, identical on x86 and x64). Windows never replaces a
/// destination that another handle has open: FALSE + ERROR_ACCESS_DENIED for
/// every share mode, FILE_SHARE_DELETE included, and both files are left
/// alone. A source held open moves only when that handle shares delete;
/// otherwise FALSE + ERROR_SHARING_VIOLATION.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/kernel32/filesystem/file_ops.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <capsule/vfs/vfs.hpp>
#include <capsule/vfs/host_filesystem.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace vitreo;
using namespace vitreo::winapi;
using capsule::AccessMode;
using capsule::CreationDisposition;
using capsule::ShareMode;

namespace {

constexpr GuestAddr kSrcName = 0x2000;
constexpr GuestAddr kDstName = 0x3000;
constexpr GuestAddr kStack = 0x80000;
constexpr u32 kReplaceCopyWriteThrough = 0xB;  // what upc.exe passes
constexpr u32 kReplace = 0x1;

class MoveFileOpenTargetTest : public ::testing::TestWithParam<u32> {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/vitreo_mvopen_XXXXXX";
        const char* dir = ::mkdtemp(tmpl);
        ASSERT_NE(dir, nullptr);
        root_ = dir;
        ASSERT_TRUE(memory_.map_region(0x1000, 0x100000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(vfs_.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root_)).is_ok());
        cpu_.init_protected_mode();
        cpu_.set_sp(kStack);
        marshaler_.attach_cpu(cpu_);
        put(kSrcName, u"C:\\src.tmp");
        put(kDstName, u"C:\\dst.vdat");
    }
    void TearDown() override { std::filesystem::remove_all(root_); }

    void put(GuestAddr at, std::u16string_view s) {
        for (usize i = 0; i <= s.size(); ++i)
            ASSERT_TRUE(memory_.write_u16(at + i * 2, i < s.size() ? s[i] : 0).is_ok());
    }
    void reset_files() {
        std::ofstream(root_ + "/src.tmp", std::ios::trunc) << "NEW";
        std::ofstream(root_ + "/dst.vdat", std::ios::trunc) << "OLD";
    }
    std::string content(const char* name) {
        std::ifstream in(root_ + "/" + name);
        if (!in) return "<missing>";
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }
    u32 move(u32 flags, u32& gle) {
        EXPECT_TRUE(memory_.write_u32(kStack, 0xDEADBEEF).is_ok());
        EXPECT_TRUE(memory_.write_u32(kStack + 4, kSrcName).is_ok());
        EXPECT_TRUE(memory_.write_u32(kStack + 8, kDstName).is_ok());
        EXPECT_TRUE(memory_.write_u32(kStack + 12, flags).is_ok());
        set_last_error(0xDEADu);
        file_ops_.impl_MoveFileExW(marshaler_);
        gle = get_last_error();
        return static_cast<u32>(cpu_.gpr.rax);
    }

    std::string root_;
    GuestMemory memory_;
    capsule::Vfs vfs_;
    cpu::CpuState cpu_;
    Marshaler marshaler_{memory_};
    FileOpsManager file_ops_{memory_, vfs_};
};

const ShareMode kShares[] = {
    ShareMode::None, ShareMode::Read, ShareMode::ReadWrite,
    static_cast<ShareMode>(static_cast<u32>(ShareMode::Read) | static_cast<u32>(ShareMode::Delete)),
    ShareMode::All};
const AccessMode kAccesses[] = {AccessMode::Read, AccessMode::ReadWrite};

// dst_open op=0/1, every access and share: ok=0 err=5, dst=OLD src=NEW.
TEST_P(MoveFileOpenTargetTest, OpenDestinationIsNeverReplaced) {
    for (AccessMode access : kAccesses) {
        for (ShareMode share : kShares) {
            reset_files();
            auto h = vfs_.open("C:\\dst.vdat", access, share, CreationDisposition::OpenExisting);
            ASSERT_TRUE(h.is_ok());
            u32 gle = 0;
            EXPECT_EQ(move(GetParam(), gle), 0u) << static_cast<u32>(share);
            EXPECT_EQ(gle, error_codes::ERROR_ACCESS_DENIED) << static_cast<u32>(share);
            EXPECT_EQ(content("dst.vdat"), "OLD");
            EXPECT_EQ(content("src.tmp"), "NEW");
            ASSERT_TRUE(vfs_.close(h.value()).is_ok());
        }
    }
}

// Once the other handle is closed the same replace succeeds.
TEST_P(MoveFileOpenTargetTest, ClosedDestinationIsReplaced) {
    reset_files();
    u32 gle = 0;
    EXPECT_EQ(move(GetParam(), gle), 1u);
    EXPECT_EQ(content("dst.vdat"), "NEW");
    EXPECT_EQ(content("src.tmp"), "<missing>");
}

// src_open op=0/1: shares without DELETE -> err=32 and nothing moves; shares
// with DELETE -> the move succeeds.
TEST_P(MoveFileOpenTargetTest, OpenSourceMovesOnlyWithDeleteSharing) {
    for (AccessMode access : kAccesses) {
        for (ShareMode share : kShares) {
            reset_files();
            auto h = vfs_.open("C:\\src.tmp", access, share, CreationDisposition::OpenExisting);
            ASSERT_TRUE(h.is_ok());
            const bool shares_delete = (static_cast<u32>(share) & static_cast<u32>(ShareMode::Delete)) != 0;
            u32 gle = 0;
            EXPECT_EQ(move(GetParam(), gle), shares_delete ? 1u : 0u) << static_cast<u32>(share);
            if (shares_delete) {
                EXPECT_EQ(content("dst.vdat"), "NEW");
            } else {
                EXPECT_EQ(gle, error_codes::ERROR_SHARING_VIOLATION) << static_cast<u32>(share);
                EXPECT_EQ(content("dst.vdat"), "OLD");
                EXPECT_EQ(content("src.tmp"), "NEW");
            }
            ASSERT_TRUE(vfs_.close(h.value()).is_ok());
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Flags, MoveFileOpenTargetTest,
                         ::testing::Values(kReplaceCopyWriteThrough, kReplace));

}  // namespace
