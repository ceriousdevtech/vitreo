// SPDX-License-Identifier: LGPL-2.1-only

/// @file console_screen.cpp
/// @brief Console screen buffer and input queue state.
///
/// The console layer was a pass-through to the host terminal with no state of
/// its own: no cursor, no attributes, no cell contents, no input queue. Every
/// API that reads or writes those was either absent (registered as a
/// missing-export stub returning 0xFFFFFFFF) or a no-op returning TRUE.
///
/// That is fine for a program that only ever writes lines. It is not fine for
/// anything that DRIVES a console -- a progress display that rewrites a line
/// in place, an installer, or a pseudo-console consumer such as node-pty --
/// because those position the cursor, erase spans, and read input records, and
/// then expect what they wrote to still be there.

#include "winapi/kernel32/console/console.hpp"

#include "winapi/system/ntdll/nls/string_conv.hpp"
#include <algorithm>
#include <poll.h>
#include <sys/ioctl.h>
#include <cstdio>
#include <unistd.h>
#include <string_view>

namespace vitreo::winapi::inline kernel32 {

void ConsoleManager::reflow_cells_locked(i16 cols, i16 rows) {
    if (cols < 1) cols = 1;
    if (rows < 1) rows = 1;
    std::vector<Cell> next(static_cast<usize>(cols) * static_cast<usize>(rows));
    // Preserve the overlapping region so a resize does not blank the screen.
    // Windows keeps the buffer contents across SetConsoleScreenBufferSize;
    // only cells outside the new extent are lost.
    // m_buf_cols/m_buf_rows describe the LOGICAL size and are initialised to
    // 80x25 before any cells exist, so the copy bound has to come from the
    // vector itself. Trusting the dimensions on the first reflow reads off the
    // end of an empty buffer.
    const bool have_old =
        m_cells.size() == static_cast<usize>(m_buf_cols) *
                          static_cast<usize>(m_buf_rows) &&
        !m_cells.empty();
    const i16 copy_cols = have_old ? std::min(cols, m_buf_cols) : 0;
    const i16 copy_rows = have_old ? std::min(rows, m_buf_rows) : 0;
    for (i16 y = 0; y < copy_rows; ++y) {
        for (i16 x = 0; x < copy_cols; ++x) {
            next[static_cast<usize>(y) * cols + x] =
                m_cells[static_cast<usize>(y) * m_buf_cols + x];
        }
    }
    m_cells.swap(next);
    m_buf_cols = cols;
    m_buf_rows = rows;
    m_cursor_x = std::min<i16>(m_cursor_x, static_cast<i16>(cols - 1));
    m_cursor_y = std::min<i16>(m_cursor_y, static_cast<i16>(rows - 1));
}

void ConsoleManager::set_cursor_position(i16 x, i16 y) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    if (m_cells.empty()) reflow_cells_locked(m_buf_cols, m_buf_rows);
    m_cursor_x = std::clamp<i16>(x, 0, static_cast<i16>(m_buf_cols - 1));
    m_cursor_y = std::clamp<i16>(y, 0, static_cast<i16>(m_buf_rows - 1));
}

std::pair<i16, i16> ConsoleManager::cursor_position() const {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    return {m_cursor_x, m_cursor_y};
}

ConsoleManager::CursorInfo ConsoleManager::cursor_info() const {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    return m_cursor_info;
}

void ConsoleManager::set_cursor_info(const CursorInfo& info) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    m_cursor_info = info;
}

std::pair<i16, i16> ConsoleManager::buffer_size() const {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    return {m_buf_cols, m_buf_rows};
}

void ConsoleManager::set_buffer_size(i16 cols, i16 rows) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    reflow_cells_locked(cols, rows);
}

u16 ConsoleManager::text_attributes() const {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    return m_attributes;
}

void ConsoleManager::set_text_attributes(u16 attr) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    m_attributes = attr;
}

namespace {
/// Shared body of the two fills. `apply` writes one cell.
template <typename Apply>
u32 fill_cells(std::vector<ConsoleManager::Cell>& cells, i16 cols, i16 rows,
               i16 x, i16 y, u32 count, Apply apply) {
    if (cols < 1 || rows < 1) return 0;
    if (x < 0 || y < 0 || x >= cols || y >= rows) return 0;
    // A fill runs from the start coordinate and WRAPS onto the following
    // rows; it is not clipped to the starting row. It stops at the end of
    // the buffer rather than scrolling.
    usize index = static_cast<usize>(y) * static_cast<usize>(cols) +
                  static_cast<usize>(x);
    const usize total = static_cast<usize>(cols) * static_cast<usize>(rows);
    u32 written = 0;
    while (written < count && index < total) {
        apply(cells[index]);
        ++index;
        ++written;
    }
    return written;
}
} // namespace

u32 ConsoleManager::fill_output_character(i16 x, i16 y, u16 ch, u32 count) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    if (m_cells.empty()) reflow_cells_locked(m_buf_cols, m_buf_rows);
    return fill_cells(m_cells, m_buf_cols, m_buf_rows, x, y, count,
                      [ch](Cell& c) { c.ch = ch; });
}

u32 ConsoleManager::fill_output_attribute(i16 x, i16 y, u16 attr, u32 count) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    if (m_cells.empty()) reflow_cells_locked(m_buf_cols, m_buf_rows);
    return fill_cells(m_cells, m_buf_cols, m_buf_rows, x, y, count,
                      [attr](Cell& c) { c.attr = attr; });
}

// ---------------------------------------------------------------------------
// Additional screen buffers
// ---------------------------------------------------------------------------

namespace {
constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;

/// The console window, in cells: the host terminal's size, 80x25 without one
/// (as GetConsoleScreenBufferInfo reports the original buffer's window).
std::pair<i16, i16> host_window_size() {
    winsize ws{};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        return {static_cast<i16>(ws.ws_col), static_cast<i16>(ws.ws_row)};
    }
    return {80, 25};
}

bool handle_allows(u32 access, u32 bit) {
    return access == HandleAccess::All || (access & bit) != 0;
}

/// SGR for a console attribute (foreground bits 0-3, background 4-7, each
/// Blue|Green|Red|Intensity; ANSI orders its three bits Red|Green|Blue).
std::string sgr_for(u16 attr) {
    auto ansi_of = [](u16 bits) {
        return ((bits & 0x4) >> 2) | (bits & 0x2) | ((bits & 0x1) << 2);
    };
    char vt[32];
    const int n = std::snprintf(vt, sizeof(vt), "\x1b[0;%d;%dm",
                                ((attr & 0x08) ? 90 : 30) + static_cast<int>(ansi_of(attr & 7)),
                                ((attr & 0x80) ? 100 : 40) + static_cast<int>(ansi_of((attr >> 4) & 7)));
    return n > 0 ? std::string(vt, static_cast<usize>(n)) : std::string();
}

std::string utf8_of_unit(u16 unit) {
    return utf16_to_utf8(&unit, 1);
}
} // namespace

void ConsoleManager::collect_buffers_locked() {
    for (auto it = m_buffers.begin(); it != m_buffers.end();) {
        if (m_handles.count_object(it->get(), HandleType::ConsoleOutput) == 0) {
            if (m_active_buffer == it->get()) m_active_buffer = nullptr;
            it = m_buffers.erase(it);
        } else {
            ++it;
        }
    }
}

ConsoleManager::ScreenBuffer* ConsoleManager::find_buffer_locked(Handle h) {
    collect_buffers_locked();
    void* object = m_handles.get(h, HandleType::ConsoleOutput);
    if (object == nullptr) return nullptr;
    for (auto& b : m_buffers) {
        if (b.get() == object) return b.get();
    }
    return nullptr;
}

bool ConsoleManager::is_screen_buffer(Handle h) const {
    if (is_output_handle(h)) return true;
    auto* self = const_cast<ConsoleManager*>(this);
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    return self->find_buffer_locked(h) != nullptr;
}

std::pair<i16, i16> ConsoleManager::console_window_size() const {
    return m_window_size_query ? m_window_size_query() : host_window_size();
}

void ConsoleManager::follow_host_extent_locked() {
    if (m_extent_set) return;
    const auto [cols, rows] = console_window_size();
    const i16 buf_rows = static_cast<i16>(std::min(static_cast<int>(rows) * 50, 32767));
    if (cols != m_buf_cols || buf_rows != m_buf_rows) reflow_cells_locked(cols, buf_rows);
    m_window = Region{0, 0, static_cast<i16>(cols - 1), static_cast<i16>(rows - 1)};
}

ConsoleManager::BufferInfo ConsoleManager::screen_buffer_info(Handle h) {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    // dwMaximumWindowSize: the largest window the buffer and the console
    // window allow (~sbi rows: min(buffer, screen) per axis).
    const auto [max_cols, max_rows] = console_window_size();
    if (const ScreenBuffer* b = find_buffer_locked(h)) {
        return BufferInfo{b->cols, b->rows, b->cursor_x, b->cursor_y, b->attributes, b->window,
                          std::min(b->cols, max_cols), std::min(b->rows, max_rows)};
    }
    follow_host_extent_locked();
    return BufferInfo{m_buf_cols, m_buf_rows, m_cursor_x, m_cursor_y, m_attributes, m_window,
                      std::min(m_buf_cols, max_cols), std::min(m_buf_rows, max_rows)};
}

bool ConsoleManager::set_screen_buffer_size(Handle h, i16 cols, i16 rows) {
    // https://learn.microsoft.com/en-us/windows/console/setconsolescreenbuffersize
    // The handle needs GENERIC_READ. The new size cannot be smaller than
    // the buffer's window (~sbi_conout rows: 80 columns under a 120-column
    // window leaves the buffer unchanged). Cells in the overlap are kept;
    // the window moves up/left to stay inside a smaller buffer.
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    ScreenBuffer* extra = find_buffer_locked(h);
    if (extra == nullptr && !is_output_handle(h)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return false;
    }
    if (!handle_allows(m_handles.get_access(h), kGenericRead)) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return false;
    }
    if (extra == nullptr) follow_host_extent_locked();
    Region& window = extra ? extra->window : m_window;
    if (cols < window.right - window.left + 1 || rows < window.bottom - window.top + 1) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    if (extra != nullptr) {
        std::vector<Cell> next(static_cast<usize>(cols) * static_cast<usize>(rows),
                               Cell{u' ', extra->attributes});
        const i16 copy_cols = std::min(cols, extra->cols);
        const i16 copy_rows = std::min(rows, extra->rows);
        for (i16 y = 0; y < copy_rows; ++y) {
            for (i16 x = 0; x < copy_cols; ++x) {
                next[static_cast<usize>(y) * cols + x] =
                    extra->cells[static_cast<usize>(y) * extra->cols + x];
            }
        }
        extra->cells.swap(next);
        extra->cols = cols;
        extra->rows = rows;
        extra->cursor_x = std::min<i16>(extra->cursor_x, static_cast<i16>(cols - 1));
        extra->cursor_y = std::min<i16>(extra->cursor_y, static_cast<i16>(rows - 1));
    } else {
        reflow_cells_locked(cols, rows);
        m_extent_set = true;
    }
    if (window.right > cols - 1) {
        const i16 shift = static_cast<i16>(window.right - (cols - 1));
        window.left = static_cast<i16>(window.left - shift);
        window.right = static_cast<i16>(window.right - shift);
    }
    if (window.bottom > rows - 1) {
        const i16 shift = static_cast<i16>(window.bottom - (rows - 1));
        window.top = static_cast<i16>(window.top - shift);
        window.bottom = static_cast<i16>(window.bottom - shift);
    }
    return true;
}

bool ConsoleManager::set_console_window(Handle h, bool absolute, const Region& rect) {
    // https://learn.microsoft.com/en-us/windows/console/setconsolewindowinfo
    // The handle needs GENERIC_READ. bAbsolute FALSE offsets each corner of
    // the current window. The result must lie inside the buffer with
    // Right > Left and Bottom > Top, else ERROR_INVALID_PARAMETER. Needs an
    // oracle row: a window larger than dwMaximumWindowSize is refused the
    // same way (Learn states only the buffer bounds).
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    ScreenBuffer* extra = find_buffer_locked(h);
    if (extra == nullptr && !is_output_handle(h)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return false;
    }
    if (!handle_allows(m_handles.get_access(h), kGenericRead)) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return false;
    }
    if (extra == nullptr) follow_host_extent_locked();
    Region& window = extra ? extra->window : m_window;
    const int cols = extra ? extra->cols : m_buf_cols;
    const int rows = extra ? extra->rows : m_buf_rows;
    const int left = rect.left + (absolute ? 0 : window.left);
    const int top = rect.top + (absolute ? 0 : window.top);
    const int right = rect.right + (absolute ? 0 : window.right);
    const int bottom = rect.bottom + (absolute ? 0 : window.bottom);
    const auto [max_cols, max_rows] = console_window_size();
    if (left < 0 || top < 0 || right > cols - 1 || bottom > rows - 1 ||
        right <= left || bottom <= top ||
        right - left + 1 > max_cols || bottom - top + 1 > max_rows) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    window = Region{static_cast<i16>(left), static_cast<i16>(top), static_cast<i16>(right),
                    static_cast<i16>(bottom)};
    if (extra == nullptr) m_extent_set = true;
    return true;
}

Handle ConsoleManager::create_screen_buffer(u32 access, u32 share, bool inherit, u32 flags) {
    // Measured (ccsb rows): access beyond GENERIC_READ|GENERIC_WRITE is
    // ERROR_ACCESS_DENIED (GENERIC_ALL included), share bits beyond
    // FILE_SHARE_READ|WRITE and flags other than 0 / CONSOLE_TEXTMODE_BUFFER
    // ERROR_INVALID_PARAMETER. A new buffer is the size of the console
    // window, filled with blanks in the active buffer's attributes, cursor
    // at the origin, mode ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL.
    if (!m_attached) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return INVALID_HANDLE;
    }
    if ((access & ~(kGenericRead | kGenericWrite)) != 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return INVALID_HANDLE;
    }
    if ((share & ~3u) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE;
    }
    if (flags == 2) {
        // CONSOLE_GRAPHICS_BUFFER (a bitmap buffer; faults on Windows without
        // its CONSOLE_GRAPHICS_BUFFER_INFO).
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!CreateConsoleScreenBuffer: "
                                 "CONSOLE_GRAPHICS_BUFFER\n");
        });
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE;
    }
    if (flags > 1) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE;
    }
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    collect_buffers_locked();
    auto buffer = std::make_unique<ScreenBuffer>();
    if (m_active_buffer != nullptr) {
        buffer->cols = m_active_buffer->cols;
        buffer->rows = m_active_buffer->rows;
        buffer->attributes = m_active_buffer->attributes;
    } else {
        const auto [cols, rows] = console_window_size();
        buffer->cols = cols;
        buffer->rows = rows;
        buffer->attributes = m_attributes;
    }
    buffer->window = Region{0, 0, static_cast<i16>(buffer->cols - 1),
                            static_cast<i16>(buffer->rows - 1)};
    buffer->cells.assign(static_cast<usize>(buffer->cols) * static_cast<usize>(buffer->rows),
                         Cell{u' ', buffer->attributes});
    const Handle h = m_handles.allocate(HandleType::ConsoleOutput, buffer.get(),
                                        inherit ? HandleFlags::Inherit : 0u, access);
    if (h == NULL_HANDLE) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE;
    }
    buffer->first_handle = h;
    m_buffers.push_back(std::move(buffer));
    return h;
}

std::string ConsoleManager::render_buffer_locked(const ScreenBuffer& b) const {
    std::string out = "\x1b[H";
    u16 attr = 0xFFFF;
    for (i16 y = 0; y < b.rows; ++y) {
        char vt[24];
        const int n = std::snprintf(vt, sizeof(vt), "\x1b[%d;1H", y + 1);
        if (n > 0) out.append(vt, static_cast<usize>(n));
        for (i16 x = 0; x < b.cols; ++x) {
            const Cell& c = b.cells[static_cast<usize>(y) * b.cols + x];
            if (c.attr != attr) { out += sgr_for(c.attr); attr = c.attr; }
            out += utf8_of_unit(c.ch == 0 ? u' ' : c.ch);
        }
    }
    char vt[24];
    const int n = std::snprintf(vt, sizeof(vt), "\x1b[%d;%dH", b.cursor_y + 1, b.cursor_x + 1);
    if (n > 0) out.append(vt, static_cast<usize>(n));
    out += sgr_for(b.attributes);
    return out;
}

bool ConsoleManager::set_active_screen_buffer(Handle h) {
    // The original buffer (any std output handle or a duplicate) or one of
    // ours; anything else, NULL and INVALID_HANDLE_VALUE included, is
    // ERROR_INVALID_HANDLE (scasb rows). The host terminal shows the active
    // buffer: an additional one on the alternate screen, redrawn whole.
    std::string vt;
    {
        std::lock_guard<std::mutex> lock(m_screen_mutex);
        ScreenBuffer* target = find_buffer_locked(h);
        if (target == nullptr) {
            const Handle c = canonical(h);
            const bool original = m_attached && h != NULL_HANDLE && !is_redirected(h) &&
                                  (c == m_stdout_handle || c == m_stderr_handle);
            if (!original) {
                set_last_error(error_codes::ERROR_INVALID_HANDLE);
                return false;
            }
        }
        if (target == m_active_buffer) return true;
        if (target != nullptr) {
            vt = (m_active_buffer == nullptr ? "\x1b[?1049h" : "") + render_buffer_locked(*target);
        } else {
            vt = "\x1b[?1049l";
        }
        m_active_buffer = target;
    }
    write_host_output(vt);
    return true;
}

Handle ConsoleManager::active_screen_buffer_handle() {
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    collect_buffers_locked();
    if (m_active_buffer == nullptr) return m_stdout_handle;
    // The handle the buffer was created with, or any still-open duplicate.
    if (m_handles.get(m_active_buffer->first_handle, HandleType::ConsoleOutput) == m_active_buffer) {
        return m_active_buffer->first_handle;
    }
    return m_stdout_handle;
}

void ConsoleManager::mirror_if_active(Handle h) {
    std::string vt;
    {
        std::lock_guard<std::mutex> lock(m_screen_mutex);
        ScreenBuffer* b = find_buffer_locked(h);
        if (b == nullptr || b != m_active_buffer) return;
        vt = render_buffer_locked(*b);
    }
    write_host_output(vt);
}

void ConsoleManager::write_screen_buffer_text(Handle h, const std::vector<u16>& text) {
    // WriteConsole into a buffer's cells at its cursor, in its attributes:
    // with ENABLE_PROCESSED_OUTPUT, BS/TAB/LF/CR/BEL act (LF also returns the
    // carriage unless DISABLE_NEWLINE_AUTO_RETURN); with ENABLE_WRAP_AT_EOL
    // the cursor wraps at the last column, otherwise it stays on it; moving
    // past the last row scrolls the buffer up one row.
    bool shown = false;
    {
        std::lock_guard<std::mutex> lock(m_screen_mutex);
        ScreenBuffer* b = find_buffer_locked(h);
        if (b == nullptr) return;
        const bool processed = (b->mode & ENABLE_PROCESSED_OUTPUT) != 0;
        const bool wrap = (b->mode & ENABLE_WRAP_AT_EOL) != 0;
        const bool auto_return = (b->mode & DISABLE_NEWLINE_AUTO_RETURN) == 0;
        auto newline = [&] {
            if (b->cursor_y + 1 < b->rows) {
                ++b->cursor_y;
                return;
            }
            const usize cols = static_cast<usize>(b->cols);
            b->cells.erase(b->cells.begin(), b->cells.begin() + static_cast<isize>(cols));
            b->cells.insert(b->cells.end(), cols, Cell{u' ', b->attributes});
        };
        for (u16 unit : text) {
            if (processed) {
                if (unit == u'\r') { b->cursor_x = 0; continue; }
                if (unit == u'\n') { if (auto_return) b->cursor_x = 0; newline(); continue; }
                if (unit == 0x07) continue;
                if (unit == 0x08) { if (b->cursor_x > 0) --b->cursor_x; continue; }
                if (unit == u'\t') {
                    const i16 next = static_cast<i16>((b->cursor_x / 8 + 1) * 8);
                    b->cursor_x = std::min<i16>(next, static_cast<i16>(b->cols - 1));
                    continue;
                }
            }
            Cell& c = b->cells[static_cast<usize>(b->cursor_y) * b->cols + b->cursor_x];
            c.ch = unit;
            c.attr = b->attributes;
            if (b->cursor_x + 1 < b->cols) {
                ++b->cursor_x;
            } else if (wrap) {
                b->cursor_x = 0;
                newline();
            }
        }
        shown = b == m_active_buffer;
    }
    if (shown) mirror_if_active(h);
}

bool ConsoleManager::write_output_cells(Handle h, const std::vector<Cell>& cells,
                                        i16 buf_cols, i16 buf_rows, i16 from_x,
                                        i16 from_y, Region& region) {
    // WriteConsoleOutput (wcow rows): NULL handle, a buffer the handle may
    // not write, a source origin outside dwBufferSize and an inverted region
    // are ERROR_INVALID_PARAMETER; a non-buffer handle ERROR_INVALID_HANDLE.
    // The region shrinks to what the source holds from its origin, is clipped
    // to the screen buffer, and comes back as the rectangle written; a region
    // wholly outside the buffer succeeds with the rectangle left as passed.
    if (h == NULL_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    if (buf_cols <= 0 || buf_rows <= 0 || from_x < 0 || from_y < 0 ||
        from_x >= buf_cols || from_y >= buf_rows ||
        region.left > region.right || region.top > region.bottom) {
        if (!is_screen_buffer(h)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return false;
        }
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    std::string vt;
    bool shown = false;
    {
        std::lock_guard<std::mutex> lock(m_screen_mutex);
        ScreenBuffer* extra = find_buffer_locked(h);
        const bool original = extra == nullptr && is_output_handle(h);
        if (extra == nullptr && !original) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return false;
        }
        if (!handle_allows(m_handles.get_access(h), kGenericWrite)) {
            // Rejected by the console host, which empties the rectangle.
            region.right = static_cast<i16>(region.left - 1);
            region.bottom = static_cast<i16>(region.top - 1);
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return false;
        }
        if (original && m_cells.empty()) reflow_cells_locked(m_buf_cols, m_buf_rows);
        std::vector<Cell>& dst = extra ? extra->cells : m_cells;
        const i16 cols = extra ? extra->cols : m_buf_cols;
        const i16 rows = extra ? extra->rows : m_buf_rows;
        const int width = std::min<int>(region.right - region.left + 1, buf_cols - from_x);
        const int height = std::min<int>(region.bottom - region.top + 1, buf_rows - from_y);
        const int l = std::max<int>(region.left, 0);
        const int t = std::max<int>(region.top, 0);
        const int r = std::min<int>(region.left + width - 1, cols - 1);
        const int bt = std::min<int>(region.top + height - 1, rows - 1);
        if (l > r || t > bt) return true;
        for (int y = t; y <= bt; ++y) {
            for (int x = l; x <= r; ++x) {
                const usize src = static_cast<usize>(from_y + (y - region.top)) * buf_cols +
                                  static_cast<usize>(from_x + (x - region.left));
                if (src < cells.size()) dst[static_cast<usize>(y) * cols + x] = cells[src];
            }
        }
        region = Region{static_cast<i16>(l), static_cast<i16>(t), static_cast<i16>(r),
                        static_cast<i16>(bt)};
        shown = extra ? extra == m_active_buffer : m_active_buffer == nullptr;
        if (shown && original) {
            // Mirror the rectangle to the host terminal, then put the cursor back.
            u16 attr = 0xFFFF;
            for (int y = t; y <= bt; ++y) {
                char cup[24];
                const int n = std::snprintf(cup, sizeof(cup), "\x1b[%d;%dH", y + 1, l + 1);
                if (n > 0) vt.append(cup, static_cast<usize>(n));
                for (int x = l; x <= r; ++x) {
                    const Cell& c = dst[static_cast<usize>(y) * cols + x];
                    if (c.attr != attr) { vt += sgr_for(c.attr); attr = c.attr; }
                    vt += utf8_of_unit(c.ch == 0 ? u' ' : c.ch);
                }
            }
            char cup[24];
            const int n = std::snprintf(cup, sizeof(cup), "\x1b[%d;%dH", m_cursor_y + 1, m_cursor_x + 1);
            if (n > 0) vt.append(cup, static_cast<usize>(n));
            vt += sgr_for(m_attributes);
        }
    }
    if (!vt.empty()) write_host_output(vt);
    else if (shown) mirror_if_active(h);
    return true;
}

bool ConsoleManager::read_output_cells(Handle h, std::vector<Cell>& cells, i16 buf_cols,
                                       i16 buf_rows, i16 from_x, i16 from_y,
                                       Region& region, std::vector<u8>& copied) {
    copied.assign(cells.size(), 0);
    // ReadConsoleOutput (rcow rows): a non-buffer handle is
    // ERROR_INVALID_HANDLE, one without GENERIC_READ ERROR_ACCESS_DENIED; an
    // inverted region fails ERROR_INVALID_FUNCTION and comes back empty
    // (Right = Left-1, Bottom = Top-1). Otherwise the same shrink and clip as
    // WriteConsoleOutput; only the cells copied are written.
    std::lock_guard<std::mutex> lock(m_screen_mutex);
    ScreenBuffer* extra = find_buffer_locked(h);
    const bool original = extra == nullptr && is_output_handle(h);
    if (extra == nullptr && !original) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return false;
    }
    if (!handle_allows(m_handles.get_access(h), kGenericRead)) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return false;
    }
    if (buf_cols <= 0 || buf_rows <= 0 || from_x < 0 || from_y < 0 ||
        from_x >= buf_cols || from_y >= buf_rows) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }
    if (region.left > region.right || region.top > region.bottom) {
        region.right = static_cast<i16>(region.left - 1);
        region.bottom = static_cast<i16>(region.top - 1);
        set_last_error(error_codes::ERROR_INVALID_FUNCTION);
        return false;
    }
    if (original && m_cells.empty()) reflow_cells_locked(m_buf_cols, m_buf_rows);
    const std::vector<Cell>& src = extra ? extra->cells : m_cells;
    const i16 cols = extra ? extra->cols : m_buf_cols;
    const i16 rows = extra ? extra->rows : m_buf_rows;
    const int width = std::min<int>(region.right - region.left + 1, buf_cols - from_x);
    const int height = std::min<int>(region.bottom - region.top + 1, buf_rows - from_y);
    const int l = std::max<int>(region.left, 0);
    const int t = std::max<int>(region.top, 0);
    const int r = std::min<int>(region.left + width - 1, cols - 1);
    const int bt = std::min<int>(region.top + height - 1, rows - 1);
    if (l > r || t > bt) return true;
    for (int y = t; y <= bt; ++y) {
        for (int x = l; x <= r; ++x) {
            const usize dst = static_cast<usize>(from_y + (y - region.top)) * buf_cols +
                              static_cast<usize>(from_x + (x - region.left));
            if (dst < cells.size()) {
                cells[dst] = src[static_cast<usize>(y) * cols + x];
                copied[dst] = 1;
            }
        }
    }
    region = Region{static_cast<i16>(l), static_cast<i16>(t), static_cast<i16>(r),
                    static_cast<i16>(bt)};
    return true;
}

void ConsoleManager::write_host_output(std::string_view bytes) {
    if (bytes.empty()) return;
    dispatch_output(m_stdout_handle, bytes);
}

namespace {

/// Key record for one typed UTF-16 unit, US layout (winuser.h VK_* values).
ConsoleManager::InputRecord key_record_for_unit(u16 unit, bool down) {
    constexpr u32 SHIFT_PRESSED = 0x0010;
    constexpr u32 LEFT_CTRL_PRESSED = 0x0008;
    constexpr u16 VK_BACK = 0x08, VK_TAB = 0x09, VK_RETURN = 0x0D,
                  VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_PACKET = 0xE7;
    ConsoleManager::InputRecord r{};
    r.event_type = 1;  // KEY_EVENT
    r.key_down = down;
    r.repeat = 1;
    r.unicode_char = unit;
    if (unit >= 'a' && unit <= 'z') {
        r.virtual_key = static_cast<u16>(unit - 'a' + 'A');
    } else if (unit >= 'A' && unit <= 'Z') {
        r.virtual_key = unit;
        r.control_key_state = SHIFT_PRESSED;
    } else if (unit >= '0' && unit <= '9') {
        r.virtual_key = unit;
    } else if (unit == ' ') {
        r.virtual_key = VK_SPACE;
    } else if (unit == '\r' || unit == '\n') {
        r.virtual_key = VK_RETURN;
        r.unicode_char = '\r';
    } else if (unit == '\t') {
        r.virtual_key = VK_TAB;
    } else if (unit == 0x08 || unit == 0x7F) {
        r.virtual_key = VK_BACK;
        r.unicode_char = 0x08;
    } else if (unit == 0x1B) {
        r.virtual_key = VK_ESCAPE;
    } else if (unit >= 1 && unit <= 26) {
        r.virtual_key = static_cast<u16>('A' + unit - 1);
        r.control_key_state = LEFT_CTRL_PRESSED;
    } else {
        // A character with no key on the US layout arrives as VK_PACKET, the
        // virtual key Windows uses for Unicode input.
        r.virtual_key = VK_PACKET;
    }
    return r;
}

bool default_input_ready() {
    pollfd p{STDIN_FILENO, POLLIN, 0};
    return ::poll(&p, 1, 0) > 0 && (p.revents & (POLLIN | POLLHUP)) != 0;
}

} // namespace

std::vector<u16> ConsoleManager::pull_host_text() {
    std::lock_guard<std::mutex> host_lock(m_host_read_mutex);
    std::string bytes = m_input_cb ? m_input_cb() : std::string{};
    if (bytes.empty()) {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        m_host_input_eof = true;
        m_input_cv.notify_all();
        return {};
    }
    bytes.insert(0, m_pending_utf8);
    m_pending_utf8.clear();
    // Keep an incomplete trailing UTF-8 sequence for the next chunk.
    usize cut = bytes.size();
    for (usize back = 1; back <= 3 && back <= bytes.size(); ++back) {
        const u8 c = static_cast<u8>(bytes[bytes.size() - back]);
        if ((c & 0xC0) == 0x80) continue;          // continuation byte
        const usize need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3
                         : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (need > back) cut = bytes.size() - back;
        break;
    }
    m_pending_utf8 = bytes.substr(cut);
    bytes.resize(cut);
    const std::u16string units = utf8_to_utf16_lossy(bytes);
    return std::vector<u16>(units.begin(), units.end());
}

void ConsoleManager::queue_text_records_locked(const std::vector<u16>& text) {
    for (const u16 unit : text) {
        m_input_queue.push_back(key_record_for_unit(unit, true));
        m_input_queue.push_back(key_record_for_unit(unit, false));
    }
    if (!text.empty()) {
        note_input_available_locked(true);
        m_input_cv.notify_all();
    }
}

u32 ConsoleManager::pending_input_events() const {
    // GetNumberOfConsoleInputEvents counts unread records, including host
    // keystrokes that are already available (pulled without blocking).
    auto* self = const_cast<ConsoleManager*>(this);
    bool pull = false;
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        pull = m_input_queue.empty() && !m_host_input_eof;
    }
    if (pull && (m_input_ready_cb ? m_input_ready_cb() : default_input_ready())) {
        const auto text = self->pull_host_text();
        std::lock_guard<std::mutex> lock(m_input_mutex);
        self->queue_text_records_locked(text);
    }
    std::lock_guard<std::mutex> lock(m_input_mutex);
    return static_cast<u32>(m_input_queue.size());
}

void ConsoleManager::flush_input() {
    // Learn (FlushConsoleInputBuffer): "All input records currently in the
    // input buffer are discarded." Keystrokes the host already has count as
    // buffered; take them without blocking and drop them with the rest.
    bool pull = false;
    {
        std::lock_guard<std::mutex> lock(m_input_mutex);
        pull = !m_host_input_eof;
    }
    if (pull && (m_input_ready_cb ? m_input_ready_cb() : default_input_ready())) {
        (void)pull_host_text();
    }
    std::lock_guard<std::mutex> lock(m_input_mutex);
    m_input_queue.clear();
}

u32 ConsoleManager::read_input(std::vector<InputRecord>& out, u32 max_records,
                               bool peek) {
    out.clear();
    if (max_records == 0) return 0;
    std::unique_lock<std::mutex> lock(m_input_mutex);
    if (m_input_queue.empty() && !m_host_input_eof &&
        (!peek || (m_input_ready_cb ? m_input_ready_cb() : default_input_ready()))) {
        lock.unlock();
        const auto text = pull_host_text();
        lock.lock();
        queue_text_records_locked(text);
    }
    if (!peek) {
        // ReadConsoleInput does not return until a record exists. Once the
        // host input has ended only WriteConsoleInput can supply one.
        while (m_input_queue.empty()) {
            if (!m_host_input_eof) {
                lock.unlock();
                const auto text = pull_host_text();
                lock.lock();
                queue_text_records_locked(text);
                continue;
            }
            m_input_cv.wait(lock);
        }
    }
    const u32 n = std::min<u32>(max_records,
                                static_cast<u32>(m_input_queue.size()));
    out.reserve(n);
    for (u32 i = 0; i < n; ++i) out.push_back(m_input_queue[i]);
    // PeekConsoleInput leaves the records queued; ReadConsoleInput consumes
    // them. Sharing one path keeps the two from drifting apart, which is how
    // a peek that silently consumed would present as dropped input.
    if (!peek) {
        m_input_queue.erase(m_input_queue.begin(),
                            m_input_queue.begin() + static_cast<isize>(n));
        note_input_available_locked(!m_input_queue.empty());
    }
    return n;
}

u32 ConsoleManager::write_input(const std::vector<InputRecord>& records) {
    std::lock_guard<std::mutex> lock(m_input_mutex);
    for (const InputRecord& r : records) m_input_queue.push_back(r);
    if (!records.empty()) note_input_available_locked(true);
    m_input_cv.notify_all();
    return static_cast<u32>(records.size());
}

std::vector<u16> ConsoleManager::read_text(u32 max_units, u32 wakeup_mask) {
    std::vector<u16> out;
    if (max_units == 0) return out;
    std::unique_lock<std::mutex> lock(m_input_mutex);
    // Characters typed as key events (WriteConsoleInput or keystrokes a
    // ReadConsoleInput caller did not consume) are read first.
    const auto push_text = [&](u16 unit) {
        if (unit == '\n' || unit == '\r') {
            m_pending_text.push_back('\r');
            m_pending_text.push_back('\n');
        } else {
            m_pending_text.push_back(unit);
        }
    };
    while (!m_input_queue.empty()) {
        const InputRecord r = m_input_queue.front();
        m_input_queue.pop_front();
        if (r.event_type == 1 && r.key_down && r.unicode_char != 0) {
            for (u16 i = 0; i < std::max<u16>(r.repeat, 1); ++i) push_text(r.unicode_char);
        }
    }
    if (m_pending_text.empty() && !m_host_input_eof) {
        lock.unlock();
        const auto text = pull_host_text();
        lock.lock();
        for (const u16 unit : text) push_text(unit);
    }
    // Line input returns one line per call; a wake-up control character
    // ends the read right after it.
    while (!m_pending_text.empty() && out.size() < max_units) {
        const u16 unit = m_pending_text.front();
        m_pending_text.pop_front();
        out.push_back(unit);
        if (unit == '\n') break;
        if (unit < 32 && (wakeup_mask & (1u << unit)) != 0) break;
    }
    return out;
}

} // namespace vitreo::winapi::kernel32
