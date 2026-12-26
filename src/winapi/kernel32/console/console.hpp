#pragma once

/// @file console.hpp
/// @brief Console I/O emulation (WIN32-032)
///
/// Implements GetStdHandle, WriteConsoleA/W, ReadConsoleA,
/// GetConsoleMode, and SetConsoleMode for Win32 guest processes.

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/kernel32/console/pseudo_console.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Standard Handle Constants (matches Windows)
// =============================================================================

constexpr u32 STD_INPUT_HANDLE  = static_cast<u32>(-10);
constexpr u32 STD_OUTPUT_HANDLE = static_cast<u32>(-11);
constexpr u32 STD_ERROR_HANDLE  = static_cast<u32>(-12);

// =============================================================================
// Console Mode Flags (matches Windows)
// =============================================================================

/// Input mode flags
constexpr u32 ENABLE_PROCESSED_INPUT        = 0x0001;
constexpr u32 ENABLE_LINE_INPUT             = 0x0002;
constexpr u32 ENABLE_ECHO_INPUT             = 0x0004;
constexpr u32 ENABLE_WINDOW_INPUT           = 0x0008;
constexpr u32 ENABLE_MOUSE_INPUT            = 0x0010;
constexpr u32 ENABLE_INSERT_MODE            = 0x0020;
constexpr u32 ENABLE_QUICK_EDIT_MODE        = 0x0040;
constexpr u32 ENABLE_EXTENDED_FLAGS         = 0x0080;
constexpr u32 ENABLE_AUTO_POSITION          = 0x0100;
constexpr u32 ENABLE_VIRTUAL_TERMINAL_INPUT = 0x0200;

/// Output mode flags
constexpr u32 ENABLE_PROCESSED_OUTPUT            = 0x0001;
constexpr u32 ENABLE_WRAP_AT_EOL                 = 0x0002;
constexpr u32 ENABLE_VIRTUAL_TERMINAL_PROCESSING = 0x0004;
constexpr u32 DISABLE_NEWLINE_AUTO_RETURN        = 0x0008;
constexpr u32 ENABLE_LVB_GRID_WORLDWIDE          = 0x0010;

/// Learn SetConsoleMode: default input enables all modes except WINDOW_INPUT
/// and VIRTUAL_TERMINAL_INPUT (process_contract_probe.expected mode=1f7).
constexpr u32 DEFAULT_INPUT_MODE =
    ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
    ENABLE_MOUSE_INPUT | ENABLE_INSERT_MODE | ENABLE_QUICK_EDIT_MODE |
    ENABLE_EXTENDED_FLAGS | ENABLE_AUTO_POSITION;
/// Default output mode measured on Windows 11 (process_contract_probe
/// sharedmode: initial out mode=1f). Includes VT processing and the
/// DISABLE_NEWLINE_AUTO_RETURN / LVB bits conhost enables by default.
constexpr u32 DEFAULT_OUTPUT_MODE =
    ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL |
    ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN |
    ENABLE_LVB_GRID_WORLDWIDE;

constexpr u32 kValidInputModeMask =
    ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
    ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT | ENABLE_INSERT_MODE |
    ENABLE_QUICK_EDIT_MODE | ENABLE_EXTENDED_FLAGS | ENABLE_AUTO_POSITION |
    ENABLE_VIRTUAL_TERMINAL_INPUT;
constexpr u32 kValidOutputModeMask =
    ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL |
    ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN |
    ENABLE_LVB_GRID_WORLDWIDE;

// =============================================================================
// ConsoleManager Class
// =============================================================================

/// Manages console I/O for a guest process
///
/// Provides:
/// - Standard handle allocation (stdin, stdout, stderr)
/// - WriteConsoleA / WriteConsoleW output
/// - ReadConsoleA input
/// - Console mode get/set
///
/// For testability, output and input are routed through configurable callbacks.
/// Defaults write to STDOUT_FILENO/STDERR_FILENO and read from STDIN_FILENO.
///
/// Usage:
/// @code
///     HandleTable handles;
///     ConsoleManager cm(handles);
///     Handle h = cm.get_std_handle(STD_OUTPUT_HANDLE);
///     // ... write to console via cm.write_console_a(...)
/// @endcode
class ConsoleManager {
public:
    /// What a standard stream the process was started with really is. A
    /// process whose creator redirected a stream does not have a console
    /// handle there: GetFileType reports the pipe or file, GetConsoleMode
    /// fails with ERROR_INVALID_HANDLE, and the handle keeps working after
    /// FreeConsole (freeconsole_probe.expected).
    enum class HostStream : u8 { Console, Pipe, Disk, CharDevice };

    /// Declare stream @p index (0 input, 1 output, 2 error) redirected.
    void set_host_stream(u32 index, HostStream kind) noexcept;
    /// The redirection of the stream @p h was started as; Console when @p h
    /// is not one of the initial standard handles or was not redirected.
    [[nodiscard]] HostStream host_stream(Handle h) const noexcept;
    [[nodiscard]] bool is_redirected(Handle h) const noexcept {
        return host_stream(h) != HostStream::Console;
    }
    /// WriteFile on a redirected standard output or error handle: the bytes
    /// go to the host stream untouched, console attached or not.
    bool write_redirected(Handle h, std::string_view bytes);
    /// ReadFile on a redirected standard input handle.
    [[nodiscard]] std::string read_redirected();

    /// DuplicateHandle of a console input/output handle: a new handle to the
    /// same console object (Learn lists Console input/output among the
    /// duplicable types). Returns NULL_HANDLE (last error set) if `source` is
    /// not one of this console's handles.
    [[nodiscard]] Handle duplicate_handle(Handle source, u32 flags, u32 access);

    /// Callback types for I/O redirection
    using OutputCallback = std::function<void(std::string_view)>;
    using InputCallback  = std::function<std::string()>;

    /// Construct a ConsoleManager
    /// @param handles Reference to the process handle table
    explicit ConsoleManager(HandleTable& handles, bool attached = true);

    /// No copy (contains references)
    ConsoleManager(const ConsoleManager&) = delete;
    ConsoleManager& operator=(const ConsoleManager&) = delete;

    /// No move (contains references)
    ConsoleManager(ConsoleManager&&) = delete;
    ConsoleManager& operator=(ConsoleManager&&) = delete;

    /// Destructor
    ~ConsoleManager() = default;

    // -------------------------------------------------------------------------
    // Callback Configuration
    // -------------------------------------------------------------------------

    /// Set callback for stdout output (default: write to STDOUT_FILENO)
    void set_output_callback(OutputCallback cb);

    /// Set callback for stderr output (default: write to STDERR_FILENO)
    void set_error_callback(OutputCallback cb);

    /// Set callback for stdin input (default: read from STDIN_FILENO)
    void set_input_callback(InputCallback cb);

    /// Wire SyncManager so STD_INPUT_HANDLE is waitable (Learn WaitFor*).
    void set_sync_manager(class SyncManager* sync);

    // -------------------------------------------------------------------------
    // Win32 API Implementations
    // -------------------------------------------------------------------------

    /// GetStdHandle -- retrieve a standard device handle
    /// @param n_std_handle One of STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE
    /// @return Corresponding handle, or INVALID_HANDLE for unknown values
    /// GetStdHandle: the handle currently stored in the slot (SetStdHandle
    /// or the STARTUPINFO handles the creator passed), INVALID_HANDLE +
    /// ERROR_INVALID_HANDLE for an unknown nStdHandle or a slot holding
    /// INVALID_HANDLE_VALUE (process_contract_probe.expected).
    [[nodiscard]] Handle get_std_handle(u32 n_std_handle) const;
    /// SetStdHandle: any handle value (NULL and INVALID_HANDLE_VALUE included)
    /// replaces the slot; an unknown nStdHandle fails with ERROR_INVALID_HANDLE.
    bool set_std_handle(u32 n_std_handle, Handle handle);
    /// The value in std slot @p index (0 input, 1 output, 2 error) for host
    /// code: unlike get_std_handle it never touches the guest's last error.
    [[nodiscard]] Handle std_slot(u32 index) const {
        if (index > 2) return NULL_HANDLE;
        std::lock_guard lock(m_std_mutex);
        return m_std_slots[index];
    }
    /// Which standard console stream @p h names: 0 none, 1 input, 2 output,
    /// 3 error.
    [[nodiscard]] u32 console_handle_role(Handle h) const noexcept;
    /// The console input / output (stdout, stderr) handles of this process's
    /// own console, independent of any redirection; NULL when unattached.
    [[nodiscard]] Handle console_input_handle() const noexcept { return m_stdin_handle; }
    [[nodiscard]] Handle console_output_handle(bool error_stream) const noexcept {
        return error_stream ? m_stderr_handle : m_stdout_handle;
    }

    /// WriteConsoleA -- write ANSI text to console output
    /// @param h Console output handle (stdout or stderr)
    /// @param buffer Guest address of the character buffer
    /// @param chars_to_write Number of characters to write
    /// @param chars_written_addr Guest address to receive the number of characters written (u32)
    /// @param m Marshaler for guest memory access
    /// @return true on success, false on failure (sets last error)
    bool write_console_a(Handle h, GuestAddr buffer, u32 chars_to_write,
                         GuestAddr chars_written_addr, Marshaler& m);

    /// WriteConsoleW -- write wide (UTF-16LE) text to console output
    /// @param h Console output handle (stdout or stderr)
    /// @param buffer Guest address of the wide character buffer
    /// @param chars_to_write Number of wide characters to write
    /// @param chars_written_addr Guest address to receive the number of characters written (u32)
    /// @param m Marshaler for guest memory access
    /// @return true on success, false on failure (sets last error)
    bool write_console_w(Handle h, GuestAddr buffer, u32 chars_to_write,
                         GuestAddr chars_written_addr, Marshaler& m);

    /// ReadConsoleA -- read ANSI text from console input
    /// @param h Console input handle
    /// @param buffer Guest address of the destination buffer
    /// @param chars_to_read Maximum number of characters to read
    /// @param chars_read_addr Guest address to receive the number of characters read (u32)
    /// @param m Marshaler for guest memory access
    /// @return true on success, false on failure (sets last error)
    bool read_console_a(Handle h, GuestAddr buffer, u32 chars_to_read,
                        GuestAddr chars_read_addr, Marshaler& m);

    /// GetConsoleMode -- retrieve the current console mode
    /// @param h Console handle
    /// @param mode_addr Guest address to receive the mode flags (u32)
    /// @param m Marshaler for guest memory access
    /// @return true on success, false on failure (sets last error)
    bool get_console_mode(Handle h, GuestAddr mode_addr, Marshaler& m);

    /// SetConsoleMode -- set the console mode
    /// @param h Console handle
    /// @param mode New console mode flags
    /// @return true on success, false on failure (sets last error)
    bool set_console_mode(Handle h, u32 mode);

    /// SetConsoleTitleW -- retain the console's UTF-16 title.
    bool set_console_title_w(GuestAddr title_addr, Marshaler& m);

    /// SetConsoleTitleA -- convert from the console code page and retain the
    /// result as the title GetConsoleTitleW reads.
    bool set_console_title_a(GuestAddr title_addr, Marshaler& m);

    /// GetConsoleTitleW -- copy the retained title and return UTF-16 code units
    /// copied, excluding the null terminator.
    u32 get_console_title_w(GuestAddr buffer_addr, u32 buffer_chars,
                            Marshaler& m);

    // ---------------------------------------------------------------
    // Screen buffer  (CONSOLE_SCREEN_BUFFER_INFO and friends)
    //
    // The console used to hold no screen state at all: cursor APIs did not
    // exist, GetConsoleScreenBufferInfo synthesised a fresh answer from the
    // host tty's winsize on every call, and SetConsoleTextAttribute was a
    // no-op returning TRUE. Anything that drives a console -- a progress bar
    // that rewrites a line, an installer, node-pty -- needs the state to
    // actually persist, and needs a fill to be observable afterwards.
    // ---------------------------------------------------------------

    /// One cell of the screen buffer.
    struct Cell {
        u16 ch{u' '};      ///< UTF-16 code unit
        u16 attr{0x07};    ///< FOREGROUND_RED|GREEN|BLUE
    };

    /// CONSOLE_CURSOR_INFO.
    struct CursorInfo {
        u32  size{25};       ///< percent of cell filled, 1..100
        bool visible{true};
    };

    /// Move the cursor. Clamped to the buffer, as Windows does; an
    /// out-of-range coordinate is ERROR_INVALID_PARAMETER there, so the
    /// caller checks the bounds and this only ever receives valid ones.
    void set_cursor_position(i16 x, i16 y);
    [[nodiscard]] std::pair<i16, i16> cursor_position() const;

    [[nodiscard]] CursorInfo cursor_info() const;
    void set_cursor_info(const CursorInfo& info);

    /// Buffer dimensions, in cells.
    [[nodiscard]] std::pair<i16, i16> buffer_size() const;
    void set_buffer_size(i16 cols, i16 rows);

    [[nodiscard]] u16 text_attributes() const;
    void set_text_attributes(u16 attr);

    /// FillConsoleOutputCharacter / FillConsoleOutputAttribute. Fills `count`
    /// cells starting at (x, y), wrapping to following rows exactly as the
    /// console does, and stops at the end of the buffer.
    /// @return cells actually written.
    u32 fill_output_character(i16 x, i16 y, u16 ch, u32 count);
    u32 fill_output_attribute(i16 x, i16 y, u16 attr, u32 count);

    // ---------------------------------------------------------------
    // Additional screen buffers (CreateConsoleScreenBuffer)
    //
    // The process's original buffer is the state above, named by the
    // standard output/error handles. CreateConsoleScreenBuffer adds buffers
    // of its own, each with its own cells, cursor, attributes, cursor shape
    // and mode, named by HandleType::ConsoleOutput handles whose object is
    // the buffer. SetConsoleActiveScreenBuffer picks the one the console
    // displays (and CONOUT$ opens). Contract measured by
    // m1e_kernel32_probe (ccsb / scasb / wcow / rcow rows).
    // ---------------------------------------------------------------

    /// SMALL_RECT.
    struct Region { i16 left, top, right, bottom; };

    struct ScreenBuffer {
        i16 cols{80};
        i16 rows{25};
        i16 cursor_x{0};
        i16 cursor_y{0};
        u16 attributes{0x07};
        CursorInfo cursor_info{};
        u32 mode{ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL};
        std::vector<Cell> cells;
        Handle first_handle{NULL_HANDLE};
        Region window{0, 0, 79, 24};
    };

    /// CONSOLE_SCREEN_BUFFER_INFO of a buffer.
    struct BufferInfo {
        i16 cols, rows;
        i16 cursor_x, cursor_y;
        u16 attributes;
        Region window;
        i16 max_window_cols, max_window_rows;
    };
    /// GetConsoleScreenBufferInfo body: the additional buffer @p h names,
    /// otherwise the original one. The original buffer follows the host
    /// terminal (window = terminal, 50 screens of scrollback) until
    /// SetConsoleScreenBufferSize or SetConsoleWindowInfo sets its extent.
    [[nodiscard]] BufferInfo screen_buffer_info(Handle h);
    /// SetConsoleScreenBufferSize / SetConsoleWindowInfo bodies. Set the
    /// last error and return false on failure.
    bool set_screen_buffer_size(Handle h, i16 cols, i16 rows);
    bool set_console_window(Handle h, bool absolute, const Region& rect);

    /// The console window size in cells (default: the host terminal's,
    /// 80x25 without one). Tests pin it.
    using WindowSizeQuery = std::function<std::pair<i16, i16>()>;
    void set_window_size_query(WindowSizeQuery q) { m_window_size_query = std::move(q); }
    /// CreateConsoleScreenBuffer body (CONSOLE_TEXTMODE_BUFFER). Sets the
    /// last error and returns INVALID_HANDLE on failure.
    [[nodiscard]] Handle create_screen_buffer(u32 access, u32 share, bool inherit,
                                              u32 flags);
    /// SetConsoleActiveScreenBuffer body.
    bool set_active_screen_buffer(Handle h);
    /// The handle CONOUT$ should name: the active buffer's.
    [[nodiscard]] Handle active_screen_buffer_handle();
    /// True for a handle naming one of this console's screen buffers.
    [[nodiscard]] bool is_screen_buffer(Handle h) const;
    /// The largest console window, in cells (GetLargestConsoleWindowSize):
    /// the host terminal the console draws in is the display, so its size
    /// bounds every window; the screen buffer size does not enter into it.
    [[nodiscard]] std::pair<i16, i16> largest_window_size() const { return console_window_size(); }
    /// Run @p f on the additional buffer @p h names; false when it names
    /// none (the original buffer, or not a buffer at all).
    template <typename F>
    bool with_screen_buffer(Handle h, F&& f) {
        std::lock_guard<std::mutex> lock(m_screen_mutex);
        ScreenBuffer* b = find_buffer_locked(h);
        if (b == nullptr) return false;
        f(*b);
        return true;
    }
    /// WriteConsole into an additional buffer: processed/wrapped output into
    /// its cells, mirrored to the host terminal when it is displayed.
    void write_screen_buffer_text(Handle h, const std::vector<u16>& text);
    /// Redraw an additional buffer on the host terminal if it is displayed.
    void mirror_if_active(Handle h);
    /// WriteConsoleOutputW/A and ReadConsoleOutputW/A bodies over any
    /// buffer. @p cells is the caller's dwBufferSize array (read fills only
    /// the cells it copies). Set the last error and return false on failure.
    bool write_output_cells(Handle h, const std::vector<Cell>& cells, i16 buf_cols,
                            i16 buf_rows, i16 from_x, i16 from_y, Region& region);
    bool read_output_cells(Handle h, std::vector<Cell>& cells, i16 buf_cols,
                           i16 buf_rows, i16 from_x, i16 from_y, Region& region,
                           std::vector<u8>& copied);

    // ---------------------------------------------------------------
    // Input queue  (INPUT_RECORD)
    // ---------------------------------------------------------------

    /// A queued INPUT_RECORD, held in its decoded form. Only the fields the
    /// console APIs below actually round-trip are kept; a record type Vitreo
    /// does not model is never queued rather than queued wrong.
    struct InputRecord {
        u16 event_type{1};      ///< KEY_EVENT
        bool key_down{true};
        u16 repeat{1};
        u16 virtual_key{0};
        u16 virtual_scan{0};
        u16 unicode_char{0};
        u32 control_key_state{0};
    };

    /// Writes `bytes` to a kernel handle (a pipe). Supplied by the runtime,
    /// which owns the FileManager; ConsoleManager must not depend on it.
    using HandleWriter = std::function<bool(Handle, std::string_view)>;
    void set_handle_writer(HandleWriter w) { m_handle_writer = std::move(w); }

    /// Adopt a pseudoconsole as this process's console.
    ///
    /// Called in a child launched with PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE.
    /// Console output then goes to `output` as VT instead of the host stdout,
    /// which is the whole point: the parent reads the rendered stream from the
    /// other end of that pipe. Passing NULL_HANDLE detaches.
    void attach_pseudo_console(Handle input, Handle output);

    /// True when this process's console is a pseudoconsole.
    [[nodiscard]] bool is_pseudo_console_attached() const noexcept {
        return m_pcon_output != NULL_HANDLE;
    }
    [[nodiscard]] Handle pseudo_console_input() const noexcept {
        return m_pcon_input;
    }

    /// The process-wide ConPTY registry. A pseudoconsole is a console whose
    /// screen is a pipe; see pseudo_console.hpp.
    [[nodiscard]] PseudoConsoleManager& pseudo_consoles() noexcept {
        return m_pseudo_consoles;
    }

    /// Write raw bytes to whatever the console's stdout is wired to, without
    /// touching screen-buffer state. Used to mirror cursor/erase operations to
    /// a host terminal as VT so a real tty follows what the guest believes the
    /// screen looks like.
    void write_host_output(std::string_view bytes);

    /// GetNumberOfConsoleInputEvents.
    [[nodiscard]] u32 pending_input_events() const;
    /// FlushConsoleInputBuffer: discard every unread input record, including
    /// host keystrokes already available.
    void flush_input();

    /// ReadConsoleInput (removes) / PeekConsoleInput (leaves in place).
    /// @return records produced, at most `max_records`.
    u32 read_input(std::vector<InputRecord>& out, u32 max_records, bool peek);

    /// WriteConsoleInput -- append to the queue.
    u32 write_input(const std::vector<InputRecord>& records);

    /// ReadConsoleA/W body: up to @p max_units UTF-16 units of typed text
    /// (queued KEY_EVENT key-down characters first, then host input), keeping
    /// the unread remainder for the next read. A control character c < 32
    /// whose bit is set in @p wakeup_mask ends the read after it
    /// (CONSOLE_READCONSOLE_CONTROL.dwCtrlWakeupMask). Empty on host EOF.
    std::vector<u16> read_text(u32 max_units, u32 wakeup_mask);
    /// Host-input readiness probe for the non-blocking paths (Peek /
    /// GetNumberOfConsoleInputEvents). Default: poll(STDIN, 0).
    using InputReadyCallback = std::function<bool()>;
    void set_input_ready_callback(InputReadyCallback cb) { m_input_ready_cb = std::move(cb); }
    [[nodiscard]] bool is_attached() const noexcept { return m_attached; }
    /// GetConsoleCP / SetConsoleCP: the console input code page (default
    /// OEM-US 437; process_contract_probe.expected: 0x1b5).
    /// The console output code page (GetConsoleOutputCP), from the owner of
    /// SetConsoleOutputCP; OEM-US 437 until one is supplied.
    void set_output_code_page_query(std::function<u32()> q) { m_output_cp_query = std::move(q); }
    [[nodiscard]] u32 output_code_page() const { return m_output_cp_query ? m_output_cp_query() : 437u; }
    [[nodiscard]] u32 input_code_page() const noexcept { return m_input_cp.load(); }
    void set_input_code_page(u32 cp) noexcept { m_input_cp.store(cp); }
    /// SetConsoleCtrlHandler list (most recently added first) and the
    /// "ignore CTRL+C" process attribute. Reset by FreeConsole.
    bool add_ctrl_handler(GuestAddr routine);
    bool remove_ctrl_handler(GuestAddr routine);
    void set_ignore_ctrl_c(bool ignore) noexcept { m_ignore_ctrl_c.store(ignore); }
    [[nodiscard]] bool ignore_ctrl_c() const noexcept { return m_ignore_ctrl_c.load(); }
    [[nodiscard]] std::vector<GuestAddr> ctrl_handlers() const;
    [[nodiscard]] bool is_console_input(Handle h) const noexcept { return is_input_handle(h); }
    [[nodiscard]] bool is_console_output(Handle h) const noexcept { return is_output_handle(h); }
    /// FreeConsole: detach. The console handles stop naming a console
    /// (ERROR_INVALID_HANDLE); the std slots keep their values
    /// (process_contract_probe.expected "console state").
    void detach();

    /// SetConsoleCtrlHandler -- register/remove a guest HandlerRoutine, or
    /// (handler==0) set/clear the ignore-Ctrl+C process attribute. Removing a
    /// handler that was never added fails with ERROR_INVALID_PARAMETER
    /// (process_contract_probe.expected "== SetConsoleCtrlHandler").
    [[nodiscard]] bool set_ctrl_handler(GuestAddr handler, bool add);
    /// FreeConsole resets the control-handler list (Learn).
    void clear_ctrl_handlers();

    /// Last error for a console read/write on a handle that is not this
    /// console's: ERROR_INVALID_FUNCTION for a live non-console handle,
    /// ERROR_INVALID_HANDLE otherwise.
    [[nodiscard]] u32 read_handle_error(Handle h) const noexcept;

private:
    HandleTable& m_handles;
    bool m_attached{false};

    mutable std::mutex m_screen_mutex;
    i16 m_buf_cols{80};
    i16 m_buf_rows{25};
    i16 m_cursor_x{0};
    i16 m_cursor_y{0};
    u16 m_attributes{0x07};
    CursorInfo m_cursor_info{};
    std::vector<Cell> m_cells;      ///< m_buf_cols * m_buf_rows, row-major
    Region m_window{0, 0, 79, 24};  ///< the original buffer's window
    /// Set once the guest sets the original buffer's extent; until then it
    /// follows the host terminal.
    bool m_extent_set{false};
    /// Buffers from CreateConsoleScreenBuffer (guarded by m_screen_mutex);
    /// a buffer lives until its last handle closes.
    std::vector<std::unique_ptr<ScreenBuffer>> m_buffers;
    /// The displayed buffer; nullptr = the original one.
    ScreenBuffer* m_active_buffer{nullptr};
    WindowSizeQuery m_window_size_query;
    /// The console window size: the query's, else the host terminal's.
    [[nodiscard]] std::pair<i16, i16> console_window_size() const;
    /// Re-derive the original buffer's extent from the console window
    /// unless the guest has set it. Caller holds m_screen_mutex.
    void follow_host_extent_locked();
    /// The buffer @p h names, collecting buffers whose handles all closed
    /// (the original buffer becomes active again if the active one went).
    ScreenBuffer* find_buffer_locked(Handle h);
    void collect_buffers_locked();
    /// VT for the whole of @p b (alternate-screen redraw).
    [[nodiscard]] std::string render_buffer_locked(const ScreenBuffer& b) const;

    PseudoConsoleManager m_pseudo_consoles;

    /// Set in a child whose console IS a pseudoconsole (see
    /// attach_pseudo_console). Output is routed to m_pcon_output instead of
    /// the host callbacks.
    Handle m_pcon_input{NULL_HANDLE};
    Handle m_pcon_output{NULL_HANDLE};
    HandleWriter m_handle_writer;

    mutable std::mutex m_input_mutex;
    std::deque<InputRecord> m_input_queue;
    std::condition_variable m_input_cv;
    std::atomic<u32> m_input_cp{437};
    std::function<u32()> m_output_cp_query;
    std::atomic<bool> m_ignore_ctrl_c{false};
    mutable std::mutex m_ctrl_mutex;
    std::vector<GuestAddr> m_ctrl_handlers;   ///< registration order
    std::deque<u16> m_pending_text;   ///< typed text not yet returned by ReadConsole
    std::string m_pending_utf8;       ///< trailing partial UTF-8 sequence from the host
    bool m_host_input_eof{false};
    std::mutex m_host_read_mutex;     ///< serializes host reads
    InputReadyCallback m_input_ready_cb;
    /// Read one chunk of host input (call WITHOUT m_input_mutex) and decode
    /// it to UTF-16; sets m_host_input_eof on end of input.
    std::vector<u16> pull_host_text();
    /// Append records for typed text (key down + key up per unit). Locked.
    void queue_text_records_locked(const std::vector<u16>& text);

    /// Re-fit m_cells to the current dimensions, preserving overlap.
    /// Caller holds m_screen_mutex.
    void reflow_cells_locked(i16 cols, i16 rows);

    /// Pre-allocated standard handles
    Handle m_stdin_handle{NULL_HANDLE};
    Handle m_stdout_handle{NULL_HANDLE};
    Handle m_stderr_handle{NULL_HANDLE};
    mutable std::mutex m_std_mutex;
    /// Current GetStdHandle values, indexed STD_INPUT/OUTPUT/ERROR.
    Handle m_std_slots[3]{NULL_HANDLE, NULL_HANDLE, NULL_HANDLE};
    /// How each initial standard stream was redirected by the host.
    HostStream m_host_streams[3]{HostStream::Console, HostStream::Console, HostStream::Console};

    /// Waitable ntsync event for ConsoleInput (WaitForSingleObject on stdin).
    SyncManager* m_sync_manager{nullptr};
    u64 m_stdin_wait_nt_id{0};
    void note_input_available_locked(bool available);

    /// Per-handle console modes
    std::unordered_map<Handle, u32> m_console_modes;

    /// Duplicated handle -> the standard handle naming the same console
    /// object. Modes and routing are per object, so lookups canonicalise.
    mutable std::mutex m_alias_mutex;
    std::unordered_map<Handle, Handle> m_aliases;
    [[nodiscard]] Handle canonical(Handle h) const;

    /// Learn: STDOUT and STDERR initially name the same active screen buffer,
    /// so SetConsoleMode on either is visible through GetConsoleMode on the
    /// other. Map both (and aliases) onto the stdout mode key.
    [[nodiscard]] Handle mode_key(Handle h) const;

    /// I/O callbacks
    OutputCallback m_output_cb;
    OutputCallback m_error_cb;
    InputCallback  m_input_cb;

    mutable std::mutex m_title_mutex;
    std::vector<u16> m_title;

    /// Check whether a handle is the stdout or stderr handle
    [[nodiscard]] bool is_output_handle(Handle h) const noexcept;
    [[nodiscard]] bool is_input_handle(Handle h) const noexcept;

    /// Route output to the correct callback based on handle
    void dispatch_output(Handle h, std::string_view text);
};

// =============================================================================
// Thunk Implementations
// =============================================================================

/// GetStdHandle thunk
/// HANDLE WINAPI GetStdHandle(DWORD nStdHandle);
void impl_GetStdHandle(Marshaler& m, ConsoleManager& cm);

/// WriteConsoleA thunk
/// BOOL WINAPI WriteConsoleA(HANDLE, const VOID*, DWORD, LPDWORD, LPVOID);
void impl_WriteConsoleA(Marshaler& m, ConsoleManager& cm);

/// WriteConsoleW thunk
/// BOOL WINAPI WriteConsoleW(HANDLE, const VOID*, DWORD, LPDWORD, LPVOID);
void impl_WriteConsoleW(Marshaler& m, ConsoleManager& cm);

/// ReadConsoleA thunk
/// BOOL WINAPI ReadConsoleA(HANDLE, LPVOID, DWORD, LPDWORD, LPVOID);
void impl_ReadConsoleA(Marshaler& m, ConsoleManager& cm);

/// GetConsoleMode thunk
/// BOOL WINAPI GetConsoleMode(HANDLE, LPDWORD);
void impl_GetConsoleMode(Marshaler& m, ConsoleManager& cm);

/// SetConsoleMode thunk
/// BOOL WINAPI SetConsoleMode(HANDLE, DWORD);
void impl_SetConsoleMode(Marshaler& m, ConsoleManager& cm);

/// SetConsoleTitleW thunk
/// BOOL WINAPI SetConsoleTitleW(LPCWSTR);
void impl_SetConsoleTitleW(Marshaler& m, ConsoleManager& cm);

/// GetConsoleTitleW thunk
/// DWORD WINAPI GetConsoleTitleW(LPWSTR, DWORD);
void impl_GetConsoleTitleW(Marshaler& m, ConsoleManager& cm);

/// Create DllExports entries for all console I/O functions
/// @param cm Reference to the ConsoleManager (captured by thunk lambdas)
/// @return DllExports containing the console API entries
DllExports make_console_exports(ConsoleManager& cm);
/// ScrollConsoleScreenBufferA/W, the tape APIs, GetConsoleProcessList,
/// SetConsoleCP and SetComputerNameExW (console_scroll_tape.cpp).
DllExports make_console_scroll_tape_exports(ConsoleManager& console, HandleTable& handles,
                                            ProcessManager& processes, Kernel32ExtManager& k32);

} // namespace vitreo::winapi::kernel32
