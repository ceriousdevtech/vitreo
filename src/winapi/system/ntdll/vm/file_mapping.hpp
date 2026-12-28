#pragma once

/// @file file_mapping.hpp
/// @brief Memory-mapped files (WIN32-066)

#include <vitreo/common.hpp>
#include "winapi/common/object_access.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/core/thunk_registry.hpp"

#include "ipc/shared_memory.hpp"

#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::inline ntdll {

/// Sentinel value matching Windows INVALID_HANDLE_VALUE for hFile
constexpr Handle FILE_MAPPING_INVALID_FILE = static_cast<Handle>(0xFFFFFFFF);

class FileManager;
class VirtualMemoryManager;

// =============================================================================
// Data Structures
// =============================================================================

/// The bytes of an image section's file as they were when the section was
/// made. A large file is cloned (the clone shares the file's blocks on disk)
/// and mapped, so that its pages are the system's to drop; a private copy of
/// the same size would be swapped out instead.
class ImageFileBytes {
public:
    ImageFileBytes() = default;
    ~ImageFileBytes();
    ImageFileBytes(const ImageFileBytes&) = delete;
    ImageFileBytes& operator=(const ImageFileBytes&) = delete;

    /// False when the file is small or its volume cannot clone.
    [[nodiscard]] bool map_clone(int fd, usize size);
    /// Room for a copy of @p size bytes, zeroed.
    [[nodiscard]] std::span<u8> allocate(usize size);
    [[nodiscard]] std::span<const u8> bytes() const noexcept {
        return m_mapped != nullptr ? std::span<const u8>(m_mapped, m_size)
                                   : std::span<const u8>(m_copy);
    }
    [[nodiscard]] bool cloned() const noexcept { return m_mapped != nullptr; }

private:
    const u8* m_mapped{nullptr};
    usize m_size{0};
    std::vector<u8> m_copy;
};

/// Host-side representation of a file-mapping object
struct FileMappingObject {
    u64 size{0};
    u32 protection{0};
    std::string name;               ///< Empty for anonymous mappings
    object_access::Descriptor security;  ///< as captured when it was created
    std::vector<u8> backing_data;   ///< Eager private snapshot when mmap is unavailable
    std::string source_path;        ///< Guest file identity survives CloseHandle.
    Handle file_handle{FILE_MAPPING_INVALID_FILE}; ///< Source file handle (INVALID = anonymous)
    /// True when CreateFileMapping used PAGE_READWRITE (or execute-readwrite).
    /// Enables FILE_MAP_WRITE views and write-back to the underlying file.
    /// PAGE_WRITECOPY is not file-writable -- COW pages never hit the file.
    bool writable{false};
    /// Cross-process backing (Stage 2). When set, views are mmap'd MAP_SHARED
    /// from this object so writes are visible across host processes; the
    /// per-process backing_data vector is unused.
    std::shared_ptr<ipc::SharedMemory> shared;
    /// Internal IPC name used to transfer an unnamed mapping to a child.
    /// This is deliberately separate from the Windows-visible object name.
    std::string transfer_name;
    /// Demand-paged host mapping of a file-backed section (Learn: creating a
    /// mapping object does not read the file; pages fault on view access).
    void* file_mmap{nullptr};
    usize file_mmap_len{0};
    /// CreateFileMapping SEC_RESERVE: MapView reserves VA; VirtualAlloc commits.
    bool sec_reserve{false};
    /// SEC_RESERVE: committed section pages as [begin, end) section byte
    /// offsets (start -> end, disjoint, merged). Commitment belongs to the
    /// section, not to the view it was made through: every view of the
    /// section sees those pages committed, with the same contents, and they
    /// stay committed after all views are unmapped (Windows
    /// sec_reserve_views_probe). Guarded by FileMappingManager::m_views_mutex.
    std::map<u64, u64> reserve_committed;
    /// CreateFileMapping SEC_IMAGE / SEC_IMAGE_NO_EXECUTE: MapView is MEM_IMAGE.
    bool sec_image{false};
    /// SEC_IMAGE_NO_EXECUTE: all image pages stay PAGE_READONLY (Windows).
    bool sec_image_no_execute{false};
    /// Raw PE bytes for SEC_IMAGE views (file snapshot at create time).
    ImageFileBytes image_pe_bytes;
    /// SEC_IMAGE: the image's preferred ImageBase. A view placed elsewhere is
    /// STATUS_IMAGE_NOT_AT_BASE from NtMapViewOfSection.
    u64 image_base{0};

    FileMappingObject() = default;
    FileMappingObject(const FileMappingObject&) = delete;
    FileMappingObject& operator=(const FileMappingObject&) = delete;
    ~FileMappingObject();

    [[nodiscard]] const Byte* section_bytes() const noexcept;
    [[nodiscard]] Byte* section_bytes() noexcept;
    [[nodiscard]] usize section_byte_count() const noexcept;
};

/// Map-time contents of a FILE_MAP_COPY view. A page that differs from it was
/// privately written, so VirtualQuery reports its WRITECOPY protection as the
/// READWRITE form (writecopy_protect_probe map copy1 written q).
struct CopyViewTemplate {
    const Byte* data{nullptr};
    usize size{0};
    usize vm_size{0};  ///< Non-zero when `data` is a host VM copy-on-write remap.

    CopyViewTemplate() = default;
    CopyViewTemplate(const CopyViewTemplate&) = delete;
    CopyViewTemplate& operator=(const CopyViewTemplate&) = delete;
    ~CopyViewTemplate();
};

/// Tracks a single mapped view in guest memory
struct MappedView {
    GuestAddr base_addr{0};
    u64 offset{0};
    u64 size{0};
    usize guest_mapped_size{0};
    u32 desired_access{0};
    u32 allocation_protection{0};
    /// Exact current guest-visible protection runs, keyed by byte offset. Do
    /// not infer these from GuestMemory: PAGE_READWRITE and PAGE_WRITECOPY
    /// share the same native flags.
    std::map<u64, u32> protection_runs;
    std::shared_ptr<FileMappingObject> mapping;
    void* shared_host_ptr{nullptr}; ///< MAP_SHARED host mmap for shared views (munmap on unmap)
    usize shared_host_len{0};
    /// Non-zero when this view replaced a placeholder. Retained so an
    /// UnmapViewOfFile2 MEM_PRESERVE_PLACEHOLDER call can restore its origin.
    u64 placeholder_group{0};
    /// MapViewOfFile(FILE_MAP_COPY): private pages must not be written back
    /// to the section object or the file (Learn: lost on UnmapViewOfFile).
    bool copy_on_write{false};
    std::shared_ptr<const CopyViewTemplate> copy_template;
    /// Guest pages are remapped onto section host pages (file_mmap), so
    /// UnmapViewOfFile must not snapshot-copy and must not munmap the section.
    bool aliases_section{false};
    /// SEC_RESERVE view: pages with protection_runs value 0 are still reserved.
    bool sec_reserve{false};
    /// Private copy at guest-page granularity (offset/base not on host pages);
    /// its region spans guest_mapped_size, not a host-page multiple.
    bool guest_granular{false};
    /// SEC_IMAGE view: VirtualQuery Type is MEM_IMAGE.
    bool sec_image{false};
};

enum class ViewDiscardResult {
    NotOwned,
    InvalidRange,
    Success,
    HostFailure,
};

enum class ViewProtectResult {
    NotOwned,
    InvalidRange,
    /// ERROR_INVALID_PARAMETER: the view's access cannot take this protection.
    InvalidProtection,
    /// Windows accepts the request but Vitreo cannot honour it (logged).
    Unimplemented,
    Success,
    HostFailure,
};

// =============================================================================
// FileMappingManager
// =============================================================================

class FileMappingManager {
public:
    FileMappingManager(HandleTable& handles, GuestMemory& memory,
                       u64 maximum_address = 0x7FFE'FFFFULL);

    /// Attach a FileManager for file-backed mapping support
    void set_file_manager(FileManager* fm) noexcept { m_file_mgr = fm; }

    /// A file handle FileManager does not own: NtCreateFile / NtOpenFile
    /// handles live in NtdllExtManager. Win32 and NT file handles share one
    /// namespace, so a section can be created over either.
    struct ForeignFile {
        u32 vfs{0xFFFFFFFFu};  ///< capsule::FileHandle (INVALID_FILE_HANDLE when unset)
        std::string path;
    };
    using ForeignFileResolver = std::function<std::optional<ForeignFile>(Handle)>;
    void set_foreign_file_resolver(ForeignFileResolver resolver) {
        m_foreign_files = std::move(resolver);
    }

    /// What NtCreateSection needs beyond CreateFileMapping's parameters.
    struct SectionCreateExtras {
        /// Rights the new handle is granted, in FILE_MAP_* bits
        /// (HandleAccess::All for CreateFileMapping's full-access handle).
        u32 granted_access{HandleAccess::All};
        /// Out: the NTSTATUS for a file SEC_IMAGE rejects
        /// (STATUS_INVALID_IMAGE_NOT_MZ / STATUS_INVALID_IMAGE_FORMAT);
        /// CreateFileMapping reports both as ERROR_BAD_EXE_FORMAT.
        u32 image_status{0};
    };

    /// Fills in the descriptor the creator passed; false with the last error
    /// set when it is malformed.
    using SecurityFactory = std::function<bool(object_access::Descriptor&)>;
    /// SyncManager::capture_object_security: the caller's owner and default
    /// DACL, then the factory's descriptor, checked.
    using SecurityCapture =
        std::function<bool(object_access::Descriptor&, const SecurityFactory&)>;
    void set_security_capture(SecurityCapture capture) {
        m_security_capture = std::move(capture);
    }

    /// CreateFileMappingW
    /// @param h_file INVALID_HANDLE (0xFFFFFFFF) for anonymous
    /// @param protect Page protection flags
    /// @param max_size Maximum size of the mapping
    /// @param name Optional mapping name (empty = anonymous)
    /// @return Valid handle on success, NULL_HANDLE on failure
    [[nodiscard]] Handle create_file_mapping(Handle h_file, u32 protect,
                                              u64 max_size, const std::string& name,
                                              bool inheritable = false,
                                              SectionCreateExtras* extras = nullptr,
                                              const SecurityFactory& security = {});

    /// OpenFileMappingW -- find an existing named mapping
    /// @param desired_access Desired access flags
    /// @param name Name to look up
    /// @return Handle or NULL_HANDLE if not found
    [[nodiscard]] Handle open_file_mapping(u32 desired_access,
                                           const std::string& name,
                                           bool inheritable = false);

    /// True when a section is named @p name (a Win32 object name, as
    /// CreateFileMapping keys it). Native opens compare names exactly unless
    /// the caller asked for OBJ_CASE_INSENSITIVE.
    [[nodiscard]] bool named_section_exists(const std::string& name,
                                            bool case_insensitive);

    /// NtOpenSection: a new handle with the rights @p granted_access to the
    /// section named @p name, or NULL_HANDLE when there is none. Sets no
    /// last error of its own.
    [[nodiscard]] Handle open_named_section(const std::string& name,
                                            bool case_insensitive,
                                            u32 granted_access,
                                            bool inheritable);

    /// Duplicate an existing mapping handle. The new handle refers to the
    /// same mapping object but has an independent HandleTable lifetime.
    /// Duplicate a mapping handle with an independently granted access mask.
    [[nodiscard]] Handle duplicate_handle(Handle source, u32 flags,
                                          u32 access);

    /// Serialize inheritable mapping handles for a CreateProcess child.
    /// A null result means a selected section could not be made transferable.
    [[nodiscard]] std::optional<std::string> prepare_inherited_handles();
    [[nodiscard]] std::optional<std::string> prepare_inherited_handles(
        std::span<const Handle> selected_handles);

    /// Import inherited mapping handles at their parent-visible HANDLE values.
    [[nodiscard]] bool import_inherited_handles(std::string_view descriptors);

    /// Serialize one section for runtime DuplicateHandle into another guest
    /// process. The result excludes any process-local HANDLE value.
    [[nodiscard]] std::optional<std::string> prepare_transferred_handle(
        Handle source, u32 access, bool inheritable);
    /// Import a runtime-transferred section and allocate a new local HANDLE.
    [[nodiscard]] Handle import_transferred_handle(
        std::string_view descriptor);

    /// MapViewOfFile -- map a view of a file-mapping into guest memory
    /// @param h_mapping Handle from create_file_mapping / open_file_mapping
    /// @param desired_access Desired access flags
    /// @param offset Offset into the mapping
    /// @param bytes_to_map Number of bytes to map (0 = entire mapping)
    /// @return Guest address of the mapped view, or 0 on failure
    [[nodiscard]] GuestAddr map_view_of_file(Handle h_mapping, u32 desired_access,
                                              u64 offset, u64 bytes_to_map);

    /// MapViewOfFileEx -- map at the caller-specified base address. A non-zero
    /// address is exact (not a hint) and must be allocation-granularity
    /// aligned; a zero address has MapViewOfFile placement semantics.
    [[nodiscard]] GuestAddr map_view_of_file_ex(
        Handle h_mapping, u32 desired_access, u64 offset, u64 bytes_to_map,
        GuestAddr base_address);

    /// MapViewOfFile3 local-process behavior. Supports ordinary placement and
    /// exact MEM_REPLACE_PLACEHOLDER section views.
    [[nodiscard]] GuestAddr map_view_of_file3(
        Handle h_mapping, GuestAddr base_address, u64 offset,
        u64 view_size, u32 allocation_type, u32 page_protection,
        VirtualMemoryManager& virtual_memory);

    /// UnmapViewOfFile -- unmap the view, or the loaded module's image, that
    /// contains @p address (any address in it: unmap_loaded_image_probe)
    /// @return true on success
    bool unmap_view_of_file(GuestAddr address);

    /// Unmaps the image of the loaded module that contains an address; false
    /// when none does. A module's image is a view as well, but ModuleManager's.
    void set_module_image_unmapper(std::function<bool(GuestAddr)> unmapper) {
        m_unmap_module_image = std::move(unmapper);
    }

    /// UnmapViewOfFile2 local-process behavior, including restoration of a
    /// replaced placeholder when MEM_PRESERVE_PLACEHOLDER is requested.
    bool unmap_view_of_file2(GuestAddr base_address, u32 unmap_flags,
                             VirtualMemoryManager& virtual_memory);

    /// FlushViewOfFile -- flush a mapped view to disk
    /// @param base_address Start of the range to flush
    /// @param num_bytes Number of bytes (0 = entire view)
    /// @return true on success
    bool flush_view_of_file(GuestAddr base_address, u64 num_bytes);

    /// If @p address falls inside a MapViewOfFile view, return that view's
    /// base and size so VirtualQuery can report MEM_MAPPED (Learn contract).
    [[nodiscard]] bool query_view(GuestAddr address, GuestAddr& view_base,
                                  u64& view_size, u32* protection = nullptr,
                                  u64* protection_run_end = nullptr,
                                  u32* allocation_protection = nullptr,
                                  bool* sec_image = nullptr,
                                  bool* page_reserved = nullptr) const noexcept;

    /// Learn SEC_RESERVE: VirtualAlloc MEM_COMMIT inside a reserved mapped
    /// view. Commits the SECTION pages: the range gets @p protect in this
    /// view, and every other view of the section that still showed those
    /// pages reserved now shows them committed with its own map protection.
    /// NotOwned when @p address is not inside a SEC_RESERVE view;
    /// InvalidProtection (ERROR_INVALID_PARAMETER) when the view's access
    /// cannot take @p protect.
    [[nodiscard]] ViewProtectResult commit_reserved_view_pages(
        GuestAddr address, u64 size, u32 protect);

    [[nodiscard]] std::string mapped_file_path(GuestAddr address) const;

    /// Discard a PAGE_READWRITE mapped-view range while preserving its view,
    /// protection, and backing ownership.
    [[nodiscard]] ViewDiscardResult discard_virtual_memory(
        GuestAddr address, u64 size);

    /// Change protection on a mapped-view subrange and retain exact Win32
    /// protection runs for VirtualQuery/DiscardVirtualMemory decisions.
    [[nodiscard]] ViewProtectResult virtual_protect_view(
        GuestAddr address, usize size, u32 new_protect, u32* old_protect);

    /// Dump candidate link-state slots (64-byte fragments in the 64-byte
    /// block region) from MAP_SHARED views so cross-process coherence can
    /// be checked.
    void dump_ipcz_router_link_state_candidates(const char* reason) const;

    /// Release this process handle's reference to a mapping object.
    bool on_handle_close(Handle handle, HandleType type) noexcept;

    /// True when [addr, addr+size) lies wholly inside a mapped view.
    ///
    /// VirtualAlloc needs this: pages of a SEC_RESERVE section are RESERVED by
    /// the mapping, and Microsoft Learn (CreateFileMapping, SEC_RESERVE) says
    /// they are committed by calling VirtualAlloc on them. A commit inside a
    /// view is therefore legitimate even though the range was never handed out
    /// by the VirtualAlloc reservation table.
    [[nodiscard]] bool range_within_mapped_view(GuestAddr addr,
                                                u64 size) const;

    /// Learn (VirtualAlloc MEM_RESET): "returns an error if you use MEM_RESET
    /// and the range of memory is mapped to a file. A shared view is only
    /// acceptable if it is mapped to a paging file."
    /// @return 0 when the range is not a view; ERROR_USER_MAPPED_FILE when it
    /// is a file-backed view; ~0u when it is a pagefile-backed view (reset OK).
    [[nodiscard]] u32 mem_reset_view_disposition(GuestAddr addr,
                                                 u64 size) const;

    /// Learn (SetEndOfFile): shrinking past an open file-mapping object or
    /// mapped view fails ERROR_USER_MAPPED_FILE. Growing while mapped is OK
    /// (files_core_probe SetEndOfFile_mapped_*).
    [[nodiscard]] bool blocks_shrink_end_of_file(Handle file_handle,
                                                 u64 new_size) const;

private:
    HandleTable& m_handles;
    GuestMemory& m_memory;
    FileManager* m_file_mgr{nullptr};
    SecurityCapture m_security_capture;
    ForeignFileResolver m_foreign_files;

    /// The VFS handle and guest path of a file handle from either manager.
    [[nodiscard]] u32 source_vfs_handle(Handle h_file) const;  // capsule::FileHandle
    [[nodiscard]] std::string source_path(Handle h_file) const;

    // create_file_mapping steps (createfilemappingw.cpp).
    [[nodiscard]] bool find_existing_named_mapping(
        const std::string& norm_name, bool inheritable, Handle& result);
    [[nodiscard]] bool init_file_backing(FileMappingObject& obj, Handle h_file,
                                         u32 protect, u64 max_size,
                                         bool want_reserve, bool want_image,
                                         const std::string& name,
                                         SectionCreateExtras* extras);
    [[nodiscard]] Handle publish_new_mapping(
        const std::shared_ptr<FileMappingObject>& obj, Handle h_file,
        const std::string& norm_name, bool inheritable,
        SectionCreateExtras* extras);

    /// Section objects by handle and by name. Guest threads call
    /// CreateFileMapping / OpenFileMapping / DuplicateHandle / CloseHandle /
    /// MapViewOfFile concurrently (the kernel object manager serializes them),
    /// so both tables are read and written only under m_mappings_mutex, held
    /// for the table operation alone -- never across file I/O, shm attach or
    /// another manager's call. A peer died in map_view_impl /
    /// duplicate_handle on torn unordered_map nodes before this lock
    /// existed. Lock order when both are needed: m_views_mutex
    /// first, then m_mappings_mutex.
    std::unordered_map<Handle, std::shared_ptr<FileMappingObject>> m_mappings;
    std::unordered_map<std::string, std::weak_ptr<FileMappingObject>> m_named_mappings;
    mutable std::mutex m_mappings_mutex;
    std::unordered_map<GuestAddr, MappedView> m_views;
    std::function<bool(GuestAddr)> m_unmap_module_image;
    mutable std::recursive_mutex m_views_mutex;

    // Prefer a high 32-bit VA for anonymous/shared views so we do not steal
    // common PE ImageBases (0x10000000 / 0x20000000 / …) that packed
    // executables require. Windows MapViewOfFile without a fixed base similarly
    // avoids the low preferred-image range. The hint must still stay inside
    // GetSystemInfo lpMaximumApplicationAddress (0x7FFEFFFF for 32-bit
    // processes that are not LARGEADDRESSAWARE).
    GuestAddr m_next_view_addr{0x79000000};   ///< Hint for mapped-view allocations
    u64 m_maximum_address{0x7FFE'FFFFULL};

    [[nodiscard]] GuestAddr map_view_impl(
        Handle h_mapping, u32 desired_access, u64 offset, u64 bytes_to_map,
        GuestAddr fixed_base, MemoryProtection native_protection,
        u32 win32_protection, u64 placeholder_group);

    // map_view_impl steps (mapviewoffile.cpp). All run under m_views_mutex.
    struct DataViewPlan;
    [[nodiscard]] bool view_fits_user_range(GuestAddr gap, usize aligned_size);
    [[nodiscard]] GuestAddr find_host_aligned_view_gap(GuestAddr min_start,
                                                       usize aligned_size,
                                                       GuestAddr base_align);
    [[nodiscard]] GuestAddr pick_unfixed_view_base(GuestAddr search_start,
                                                   usize aligned_size,
                                                   GuestAddr base_align);
    [[nodiscard]] std::shared_ptr<FileMappingObject> find_mapping_for_view(
        Handle h_mapping);
    [[nodiscard]] bool validate_view_request(
        Handle h_mapping, const FileMappingObject* obj, u32 desired_access,
        u64 offset, u64 bytes_to_map, u64 placeholder_group, u64& view_size,
        u32& section_protection_out);
    /// SEC_RESERVE: pages of [section_begin, section_end) that @p view still
    /// shows reserved become committed there with its map protection.
    void show_section_commits_in_view(MappedView& view, u64 section_begin,
                                      u64 section_end);
    [[nodiscard]] GuestAddr map_reserve_view(
        const std::shared_ptr<FileMappingObject>& mapping, u32 desired_access,
        u64 offset, u64 view_size, GuestAddr fixed_base,
        u32 section_protection);
    [[nodiscard]] GuestAddr map_image_view(
        const std::shared_ptr<FileMappingObject>& mapping, u32 desired_access,
        u64 offset, u64 bytes_to_map, GuestAddr fixed_base);
    [[nodiscard]] bool take_cow_host_snapshot(FileMappingObject* obj,
                                              u64 offset, usize aligned_size,
                                              void*& shared_host,
                                              bool& cow_host_copy);
    /// The view containing @p address, or end().
    [[nodiscard]] std::unordered_map<GuestAddr, MappedView>::iterator
    view_containing(GuestAddr address);
    /// Code run through one view of a section can be written through another
    /// (packers, and JITs that map their code twice). Tells GuestMemory which
    /// ranges of the view just recorded at @p base and of the section's other
    /// views are the same bytes.
    void link_code_views(GuestAddr base);
    [[nodiscard]] bool bind_shared_host_view(
        Handle h_mapping, FileMappingObject* obj, u64 offset,
        GuestAddr fixed_base, MemoryProtection native_protection,
        bool cow_host_copy, DataViewPlan& plan, GuestAddr& early_result);
    [[nodiscard]] bool bind_file_mmap_view(
        FileMappingObject* obj, u64 offset, GuestAddr fixed_base,
        MemoryProtection native_protection, DataViewPlan& plan);
    [[nodiscard]] bool fill_private_view(GuestAddr base, const Byte* src,
                                         usize copy_len);
    [[nodiscard]] bool bind_snapshot_view(
        Handle h_mapping, FileMappingObject* obj, u64 offset, u64 view_size,
        GuestAddr fixed_base, MemoryProtection native_protection,
        DataViewPlan& plan);
    [[nodiscard]] bool bind_private_view(
        Handle h_mapping, FileMappingObject* obj, u64 offset, u64 view_size,
        GuestAddr fixed_base, MemoryProtection native_protection,
        DataViewPlan& plan);
    [[nodiscard]] GuestAddr record_data_view(
        Handle h_mapping, const std::shared_ptr<FileMappingObject>& mapping,
        u32 desired_access, u64 offset, u64 view_size, GuestAddr fixed_base,
        u32 win32_protection, u64 placeholder_group, const DataViewPlan& plan);
    [[nodiscard]] GuestAddr map_data_view(
        Handle h_mapping, const std::shared_ptr<FileMappingObject>& mapping,
        u32 desired_access, u64 offset, u64 view_size, GuestAddr fixed_base,
        MemoryProtection native_protection, u32 win32_protection,
        u64 placeholder_group);

    [[nodiscard]] bool make_mapping_transferable(
        const std::shared_ptr<FileMappingObject>& mapping);

    /// Write backing_data back to the underlying file
    void write_back_to_file(FileMappingObject& obj);

    /// Guest-visible protection of the page at @p page_offset in @p view
    /// whose stored run value is @p stored.
    [[nodiscard]] u32 report_view_protect(const MappedView& view,
                                          u64 page_offset,
                                          u32 stored) const noexcept;
};

} // namespace vitreo::winapi::ntdll
