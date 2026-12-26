/// @file test_module_lifetime.cpp
/// @brief Tests for ModuleManager reference counting, FreeLibrary and re-attach after detach

#include "module_test_fixture.hpp"

TEST_F(ModuleManagerTest, GetModuleHandleExReferenceBalancesFreeLibrary) {
    const ModuleInfo* before =
        mm_->get_module_info_by_handle(ModuleManager::KERNEL32_BASE);
    ASSERT_NE(before, nullptr);
    ASSERT_EQ(before->ref_count, 1u);

    ASSERT_TRUE(mm_->acquire_module_reference(
        ModuleManager::KERNEL32_BASE, false));
    const ModuleInfo* acquired =
        mm_->get_module_info_by_handle(ModuleManager::KERNEL32_BASE);
    ASSERT_NE(acquired, nullptr);
    EXPECT_EQ(acquired->ref_count, 2u);

    ASSERT_TRUE(mm_->free_library(ModuleManager::KERNEL32_BASE));
    const ModuleInfo* released =
        mm_->get_module_info_by_handle(ModuleManager::KERNEL32_BASE);
    ASSERT_NE(released, nullptr);
    EXPECT_EQ(released->ref_count, 1u);
}

TEST_F(ModuleManagerTest, GetModuleHandleExPinPreventsFreeLibraryUnload) {
    ASSERT_TRUE(mm_->acquire_module_reference(
        ModuleManager::KERNEL32_BASE, true));
    const ModuleInfo* acquired =
        mm_->get_module_info_by_handle(ModuleManager::KERNEL32_BASE);
    ASSERT_NE(acquired, nullptr);
    ASSERT_TRUE(acquired->pinned);
    const u32 pinned_ref_count = acquired->ref_count;

    ASSERT_TRUE(mm_->free_library(ModuleManager::KERNEL32_BASE));
    ASSERT_TRUE(mm_->free_library(ModuleManager::KERNEL32_BASE));
    const ModuleInfo* released =
        mm_->get_module_info_by_handle(ModuleManager::KERNEL32_BASE);
    ASSERT_NE(released, nullptr);
    EXPECT_TRUE(released->pinned);
    EXPECT_EQ(released->ref_count, pinned_ref_count);
}

// =============================================================================
// FreeLibrary Tests
// =============================================================================

TEST_F(ModuleManagerTest, FreeLibraryRegisteredModule) {
    set_last_error(0xDEADu);
    EXPECT_TRUE(mm_->free_library(ModuleManager::KERNEL32_BASE));
    EXPECT_EQ(get_last_error(), 0xDEADu);  // success leaves it untouched (last_error_on_success_probe.expected)
}

TEST_F(ModuleManagerTest, FreeLibraryUnknownHandleReturnsFalse) {
    EXPECT_FALSE(mm_->free_library(0xDEADBEEF));
    EXPECT_EQ(get_last_error(), error_codes::ERROR_MOD_NOT_FOUND);
}

TEST_F(ModuleManagerTest, FreeLibrarySystemDllStaysAlive) {
    // Even after FreeLibrary, handle should still resolve
    EXPECT_TRUE(mm_->free_library(ModuleManager::KERNEL32_BASE));
    EXPECT_EQ(mm_->get_module_handle("kernel32.dll"), ModuleManager::KERNEL32_BASE);
}

TEST_F(ModuleManagerTest, DisableThreadLibraryCallsTracksLoadedModule) {
    set_last_error(0x1234);
    ASSERT_TRUE(mm_->disable_thread_library_calls(ModuleManager::KERNEL32_BASE));
    EXPECT_EQ(get_last_error(), 0x1234u);
    const ModuleInfo* info =
        mm_->get_module_info_by_handle(ModuleManager::KERNEL32_BASE);
    ASSERT_NE(info, nullptr);
    EXPECT_TRUE(info->thread_notifications_disabled);
}

TEST_F(ModuleManagerTest, DisableThreadLibraryCallsRejectsInvalidHandle) {
    // Windows 11: LdrDisableThreadCalloutsForDll answers STATUS_DLL_NOT_FOUND
    // and DisableThreadLibraryCalls reports ERROR_MOD_NOT_FOUND
    // (tests/oracle_data/ldr_modules_probe.expected
    // "DisableThreadLibraryCalls heap ok=0 err=126").
    EXPECT_FALSE(mm_->disable_thread_library_calls(0xDEADBEEF));
    EXPECT_EQ(get_last_error(), error_codes::ERROR_MOD_NOT_FOUND);
}

// =============================================================================
// Re-attach after detach (StarCraft standard.snp)
// =============================================================================
//
// free_library() sends DLL_PROCESS_DETACH but keeps the image mapped, so a
// later LoadLibrary must re-run DLL_PROCESS_ATTACH. Without it the guest gets
// back a base whose CRT has already torn down its heap and globals. Storm's
// provider enumeration does exactly load → query → free → load → bind.

TEST_F(ModuleManagerTest, ReattachDetachedModuleRunsProcessAttach) {
    std::vector<u64> reasons;
    mm_->set_guest_call([&reasons](GuestAddr, const u64* args, u32 argc, bool) -> u64 {
        if (argc >= 2) reasons.push_back(args[1]);
        return 1;  // DllMain success
    });

    ModuleInfo info;
    info.base_address = 0x1C000000;
    info.image_end    = 0x1C01A000;   // non-zero → PE-backed
    info.entry_point  = 0x1C007E9E;
    info.bitness      = 32;
    info.name         = "standard.snp.dll";
    info.ref_count    = 0;            // detached, still mapped

    EXPECT_TRUE(mm_->reattach_detached_module(info));
    ASSERT_EQ(reasons.size(), 1u);
    EXPECT_EQ(reasons[0], 1u);  // DLL_PROCESS_ATTACH
}

// tools/oracle_probe/actctx_dllmain_probe{,2}.expected: every entry-point call
// runs under the context recorded for the module, and a module with none
// recorded runs under the process default even when the caller has a context
// active ("c1 DllMain PROCESS_DETACH ... handle=null" while X is active).
TEST_F(ModuleManagerTest, EntryPointRunsUnderTheModulesRecordedActivationContext) {
    std::vector<u32> stack;          // the "thread's" activation stack
    std::vector<u32> released;
    ActivationContextHooks hooks;
    hooks.adopt = [](std::shared_ptr<const sxs::ContextData>) { return 0u; };
    hooks.capture_current = [] { return 0u; };
    hooks.release = [&released](u32 handle) { released.push_back(handle); };
    hooks.push = [&stack](u32 handle) { stack.push_back(handle); return static_cast<u32>(stack.size()); };
    hooks.pop = [&stack](u32 cookie) { stack.resize(cookie - 1); };
    mm_->set_activation_context_hooks(hooks);

    std::vector<std::vector<u32>> seen;
    mm_->set_guest_call([&](GuestAddr, const u64*, u32, bool) -> u64 {
        seen.push_back(stack);
        return 1;
    });

    ModuleInfo info;
    info.base_address = 0x1C000000;
    info.image_end    = 0x1C01A000;
    info.entry_point  = 0x1C007E9E;
    info.bitness      = 32;
    info.name         = "standard.snp.dll";
    info.ref_count    = 0;

    // The caller has context 9 active; the module's own manifest gave it 5.
    stack = {9};
    info.entry_actctx = std::make_shared<const EntryActivationContext>(5u, hooks.release);
    info.entry_actctx_from_manifest = true;
    EXPECT_TRUE(mm_->reattach_detached_module(info));
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0], (std::vector<u32>{9, 5}));
    EXPECT_EQ(stack, (std::vector<u32>{9}));   // popped on the way out
    EXPECT_TRUE(released.empty());

    // A module with no manifest records what is active at this load. Nothing
    // is: it runs under the process default (handle 0), which hides the 9.
    info.entry_actctx_from_manifest = false;
    info.ref_count = 0;
    EXPECT_TRUE(mm_->reattach_detached_module(info));
    EXPECT_EQ(released, (std::vector<u32>{5}));   // the old reference is dropped
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[1], (std::vector<u32>{9, 0}));
    EXPECT_EQ(info.entry_actctx, nullptr);

    // Context 7 is active at the next load: that is the one it records.
    hooks.capture_current = [] { return 7u; };
    mm_->set_activation_context_hooks(hooks);
    info.ref_count = 0;
    EXPECT_TRUE(mm_->reattach_detached_module(info));
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_EQ(seen[2], (std::vector<u32>{9, 7}));
    ASSERT_NE(info.entry_actctx, nullptr);
    EXPECT_EQ(info.entry_actctx->handle, 7u);
    EXPECT_EQ(stack, (std::vector<u32>{9}));
}

// tests/oracle_data/actctx_query_module_probe.expected: QueryActCtxW with
// QUERY_ACTCTX_FLAG_ACTCTX_IS_HMODULE / _IS_ADDRESS reports the context the
// module recorded at load ("hmodule plain2 ... h=X" after X was deactivated),
// NULL for a module that recorded none (the EXE, kernel32), and no module for
// an address outside every image, a value that is not a module base, or a
// module after its last FreeLibrary (126).
TEST(ModuleEntryActivationContext, QueryByModuleBaseAndByAddress) {
    for (const bool x64 : {false, true}) {
        char root_template[] = "/tmp/vitreo_qactctx_XXXXXX";
        const char* root = ::mkdtemp(root_template);
        ASSERT_NE(root, nullptr);
        const std::filesystem::path root_path(root);
        write_test_file(root_path / "plain2.dll", build_notification_test_dll(x64));

        GuestMemory memory;
        capsule::Vfs vfs;
        ASSERT_TRUE(vfs.mount_drive('C', std::make_unique<capsule::HostFileSystem>(root)).is_ok());
        ThunkRegistry registry(x64 ? 0x00007FFB00000000ull : 0x70000000ull);
        ModuleManager modules(registry);
        modules.attach_dynamic_loader(memory, vfs, x64);
        modules.set_main_module(0x00400000, "C:\\app.exe");
        modules.register_main_module_exports(0x00400000, "C:\\app.exe", 0x00410000, x64 ? 64 : 32, {});
        modules.register_module("kernel32.dll", ModuleManager::KERNEL32_BASE, "C:\\Windows\\System32\\kernel32.dll");
        modules.set_guest_call([](GuestAddr, const u64*, usize, bool) -> u64 { return 1; });

        // X (handle 0xAC000007) is active on the loading thread.
        std::vector<u32> released;
        ActivationContextHooks hooks;
        hooks.adopt = [](std::shared_ptr<const sxs::ContextData>) { return 0u; };
        hooks.capture_current = [] { return 0xAC000007u; };
        hooks.release = [&released](u32 handle) { released.push_back(handle); };
        hooks.push = [](u32) { return 1u; };
        hooks.pop = [](u32) {};
        modules.set_activation_context_hooks(hooks);

        const GuestAddr plain2 = modules.load_library("C:\\plain2.dll");
        ASSERT_NE(plain2, 0u);
        EXPECT_EQ(modules.entry_activation_context_handle(plain2, false), std::optional<u32>(0xAC000007u));
        EXPECT_EQ(modules.entry_activation_context_handle(plain2 + 1, true), std::optional<u32>(0xAC000007u));
        EXPECT_EQ(modules.entry_activation_context_handle(plain2 + 0x1000, true), std::optional<u32>(0xAC000007u));
        EXPECT_EQ(modules.entry_activation_context_handle(plain2 + 0x1000, false), std::nullopt);   // not a base
        EXPECT_EQ(modules.entry_activation_context_handle(plain2 + 0x2000, true), std::nullopt);   // past the image
        EXPECT_EQ(modules.entry_activation_context_handle(0x00400000, false), std::optional<u32>(0u));
        EXPECT_EQ(modules.entry_activation_context_handle(0x00401234, true), std::optional<u32>(0u));
        EXPECT_EQ(modules.entry_activation_context_handle(ModuleManager::KERNEL32_BASE, false), std::optional<u32>(0u));
        EXPECT_EQ(modules.entry_activation_context_handle(0x3000, true), std::nullopt);

        EXPECT_TRUE(modules.free_library(plain2));
        EXPECT_EQ(modules.entry_activation_context_handle(plain2, false), std::nullopt);
        EXPECT_EQ(modules.entry_activation_context_handle(plain2 + 1, true), std::nullopt);
        std::filesystem::remove_all(root_path);
    }
}

TEST_F(ModuleManagerTest, ReattachIsNoOpWhileStillReferenced) {
    u32 calls = 0;
    mm_->set_guest_call([&calls](GuestAddr, const u64*, u32, bool) -> u64 {
        ++calls;
        return 1;
    });

    ModuleInfo info;
    info.base_address = 0x1C000000;
    info.image_end    = 0x1C01A000;
    info.entry_point  = 0x1C007E9E;
    info.bitness      = 32;
    info.name         = "standard.snp.dll";
    info.ref_count    = 1;  // still live -- must not re-run DllMain

    EXPECT_TRUE(mm_->reattach_detached_module(info));
    EXPECT_EQ(calls, 0u);
}

TEST_F(ModuleManagerTest, ReattachPropagatesDllMainFailure) {
    mm_->set_guest_call([](GuestAddr, const u64*, u32, bool) -> u64 {
        return 0;  // DllMain reports init failure
    });

    ModuleInfo info;
    info.base_address = 0x1C000000;
    info.image_end    = 0x1C01A000;
    info.entry_point  = 0x1C007E9E;
    info.bitness      = 32;
    info.name         = "standard.snp.dll";
    info.ref_count    = 0;

    EXPECT_FALSE(mm_->reattach_detached_module(info));
}

TEST_F(ModuleManagerTest, RemapDetachedImageRestoresWritablePagesFromTemplate) {
    GuestMemory memory;
    capsule::Vfs vfs;
    mm_->attach_dynamic_loader(memory, vfs, false);

    const GuestAddr base = 0x1C000000;
    ASSERT_TRUE(memory.map_region(base, 0x3000, MemoryProtection::ReadWrite).is_ok());
    Byte* image = memory.host_ptr_mut(base, 0x3000);
    ASSERT_NE(image, nullptr);
    std::memset(image, 0xAA, 0x3000);
    image[0x2000] = 0x42;

    ModuleInfo info;
    info.base_address = base;
    info.image_end = base + 0x3000;
    info.mapped_header_size = 0x1000;
    pe::MappedSection text{};
    text.guest_address = base + 0x1000;
    text.size = 0x1000;
    text.protection = MemoryProtection::ReadExecute;
    std::memcpy(text.name, ".text", 6);
    pe::MappedSection data{};
    data.guest_address = base + 0x2000;
    data.size = 0x1000;
    data.protection = MemoryProtection::ReadWrite;
    std::memcpy(data.name, ".data", 6);
    info.mapped_sections = {text, data};
    info.path = "C:\\probe.dll";
    info.name = "probe.dll";
    info.ref_count = 0;
    info.entry_point = 0;
    auto snapshot = std::make_shared<MappedImageSnapshot>();
    auto* snapshot_bytes = new u8[0x3000];
    std::memcpy(snapshot_bytes, image, 0x3000);
    snapshot->data = snapshot_bytes;
    snapshot->size = 0x3000;
    info.mapped_image_template = std::move(snapshot);

    image[0x1000] = 0xEE;
    ASSERT_TRUE(memory.protect_region(base, 0x1000, MemoryProtection::Read).is_ok());
    ASSERT_TRUE(memory.protect_region(base + 0x1000, 0x1000,
                                      MemoryProtection::ReadExecute).is_ok());
    ASSERT_TRUE(memory.write_u8(base + 0x2000, 0xFF).is_ok());
    EXPECT_EQ(memory.read_u8(base + 0x2000).value(), 0xFF);

    EXPECT_TRUE(mm_->remap_detached_image(info));
    EXPECT_EQ(memory.read_u8(base + 0x2000).value(), 0x42);
    EXPECT_EQ(memory.read_u8(base + 0x1000).value(), 0xAA);
    EXPECT_FALSE(memory.guest_can_write(base + 0x1000, 1));
    EXPECT_EQ(memory.read_u8(base).value(), 0xAA);
}
