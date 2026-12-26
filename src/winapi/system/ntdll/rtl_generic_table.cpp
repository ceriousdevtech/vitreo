// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_generic_table.cpp
/// @brief The splay-tree RTL_GENERIC_TABLE (Learn, ntddk.h:
///        RtlInitializeGenericTable, RtlInsertElementGenericTable,
///        RtlLookupElementGenericTable, RtlDeleteElementGenericTable,
///        RtlEnumerateGenericTableWithoutSplaying), kept in guest memory in
///        Windows' own layout so callers that read the table see what they
///        would on Windows.
///
/// Measured (ntdll_staples_probe "gtab", x86 = x64 but for sizes):
///  * RTL_GENERIC_TABLE: TableRoot, InsertOrderList, OrderedPointer,
///    WhichOrderedElement, NumberGenericTableElements, CompareRoutine,
///    AllocateRoutine, FreeRoutine, TableContext (72 / 40 bytes). Init sets
///    the root NULL, the list empty, OrderedPointer = &InsertOrderList and
///    both counts 0; nothing here moves OrderedPointer afterwards.
///  * An element is RTL_SPLAY_LINKS {Parent, LeftChild, RightChild} and a
///    LIST_ENTRY in insertion order, then the caller's data at 0x28 / 0x18;
///    AllocateRoutine is asked for that header plus BufferSize, and exactly
///    BufferSize bytes are copied. The root's Parent is the root itself.
///  * CompareRoutine(Table, caller's Buffer, element data); GenericLessThan
///    (0) goes left, GenericGreaterThan (1) right, anything else matches.
///  * Insert and a successful lookup splay the element to the root
///    (bottom-up: zig, zig-zig rotating the grandparent first, zig-zag); a
///    failed lookup changes nothing. An existing match is returned with
///    NewElement FALSE and nothing allocated; a failed allocation returns
///    NULL with NewElement FALSE.
///  * Delete swaps an element with two children with its in-order
///    predecessor, unlinks it, splays the unlinked element's parent to the
///    root, removes it from the insertion list, decrements the count and
///    passes the allocation to FreeRoutine.
///  * Enumeration without splaying walks in order; RestartKey holds the
///    element (its splay links) last returned, and is left alone once the
///    walk is past the end or the table is empty.

#include "winapi/system/ntdll/rtl_staples_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"

#include <optional>

namespace vitreo::winapi::inline ntdll {

namespace {

using namespace rtl_staples;

constexpr u32 kGenericLessThan = 0;
constexpr u32 kGenericGreaterThan = 1;

struct TableLayout {
    u32 root, list, ordered, which, count, compare, allocate, free, context;
    u32 element_header;
};
constexpr TableLayout kTable64{0x00, 0x08, 0x18, 0x20, 0x24, 0x28, 0x30, 0x38, 0x40, 0x28};
constexpr TableLayout kTable32{0x00, 0x04, 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24, 0x18};

/// One call's view of a guest table. Every access that fails faults the
/// guest at that address (the native routines do not probe) and makes the
/// call stop.
struct Table {
    Marshaler& m;
    RtlStaplesCtx& c;
    GuestAddr t;
    bool x64;
    const TableLayout& L;
    u32 ps;
    bool failed{false};

    Table(Marshaler& mm, RtlStaplesCtx& cc, GuestAddr table)
        : m(mm), c(cc), t(table), x64(mm.cpu_is_64bit()), L(x64 ? kTable64 : kTable32),
          ps(x64 ? 8u : 4u) {}

    GuestAddr rd(GuestAddr a) {
        if (failed) return 0;
        const auto v = m.read_ptr(a);
        if (v.is_err()) { failed = true; fault(m, false, a); return 0; }
        return static_cast<GuestAddr>(v.value());
    }
    void wr(GuestAddr a, GuestAddr v) {
        if (failed) return;
        if (m.write_ptr(a, v).is_err()) { failed = true; fault(m, true, a); }
    }
    u32 rd32(GuestAddr a) {
        if (failed) return 0;
        const auto v = m.read_u32(a);
        if (v.is_err()) { failed = true; fault(m, false, a); return 0; }
        return v.value();
    }
    void wr32(GuestAddr a, u32 v) {
        if (failed) return;
        if (m.write_u32(a, v).is_err()) { failed = true; fault(m, true, a); }
    }

    // Splay links.
    GuestAddr parent(GuestAddr n) { return rd(n); }
    GuestAddr left(GuestAddr n) { return rd(n + ps); }
    GuestAddr right(GuestAddr n) { return rd(n + 2 * ps); }
    void set_parent(GuestAddr n, GuestAddr v) { wr(n, v); }
    void set_left(GuestAddr n, GuestAddr v) { wr(n + ps, v); }
    void set_right(GuestAddr n, GuestAddr v) { wr(n + 2 * ps, v); }
    bool is_root(GuestAddr n) { return parent(n) == n; }
    GuestAddr list_entry(GuestAddr n) const { return n + 3 * ps; }
    GuestAddr data(GuestAddr n) const { return n + L.element_header; }

    GuestAddr root() { return rd(t + L.root); }
    void set_root(GuestAddr n) { wr(t + L.root, n); }

    /// Calls a table routine with (Table, a1).
    std::optional<u64> call(u32 routine_offset, u64 a1) {
        if (failed) return std::nullopt;
        const GuestAddr fn = rd(t + routine_offset);
        if (failed) return std::nullopt;
        ModuleManager* mm = c.mgr != nullptr ? c.mgr->module_manager() : nullptr;
        if (mm == nullptr || !mm->guest_call()) {
            unimplemented_once("RtlXxxGenericTable", "no guest-call path for the table routines");
            failed = true;
            return std::nullopt;
        }
        const u64 args[2] = {t, a1};
        return mm->guest_call()(fn, args, 2, x64);
    }
    std::optional<u32> compare(GuestAddr buffer, GuestAddr node) {
        if (failed) return std::nullopt;
        const GuestAddr fn = rd(t + L.compare);
        if (failed) return std::nullopt;
        ModuleManager* mm = c.mgr != nullptr ? c.mgr->module_manager() : nullptr;
        if (mm == nullptr || !mm->guest_call()) {
            unimplemented_once("RtlXxxGenericTable", "no guest-call path for the table routines");
            failed = true;
            return std::nullopt;
        }
        const u64 args[3] = {t, buffer, data(node)};
        return static_cast<u32>(mm->guest_call()(fn, args, 3, x64));
    }

    /// The matching element, or (std::nullopt-free) the last node visited
    /// and the side a new element would take.
    struct Found {
        GuestAddr node{0};   ///< the match, or 0
        GuestAddr last{0};   ///< the last node compared (0: empty tree)
        bool go_left{false};
    };
    Found find(GuestAddr buffer) {
        Found f;
        GuestAddr n = root();
        while (n != 0 && !failed) {
            const auto r = compare(buffer, n);
            if (!r) return f;
            f.last = n;
            if (*r == kGenericLessThan) {
                f.go_left = true;
                n = left(n);
            } else if (*r == kGenericGreaterThan) {
                f.go_left = false;
                n = right(n);
            } else {
                f.node = n;
                return f;
            }
        }
        return f;
    }

    /// Replace child @p old of @p p (or the root, when @p old is the root)
    /// with @p now.
    void replace_child(GuestAddr p, GuestAddr old, GuestAddr now) {
        if (left(p) == old) set_left(p, now);
        else set_right(p, now);
    }

    /// One rotation lifting @p x over its parent.
    void rotate(GuestAddr x) {
        const GuestAddr p = parent(x);
        const bool p_root = is_root(p);
        const GuestAddr g = parent(p);
        if (left(p) == x) {
            const GuestAddr b = right(x);
            set_left(p, b);
            if (b != 0) set_parent(b, p);
            set_right(x, p);
        } else {
            const GuestAddr b = left(x);
            set_right(p, b);
            if (b != 0) set_parent(b, p);
            set_left(x, p);
        }
        set_parent(p, x);
        if (p_root) {
            set_parent(x, x);
        } else {
            set_parent(x, g);
            replace_child(g, p, x);
        }
    }

    /// Bottom-up splay of @p x to the root; returns @p x.
    GuestAddr splay(GuestAddr x) {
        while (!failed && !is_root(x)) {
            const GuestAddr p = parent(x);
            if (is_root(p)) {
                rotate(x);
                continue;
            }
            const GuestAddr g = parent(p);
            const bool x_left = left(p) == x;
            const bool p_left = left(g) == p;
            if (x_left == p_left) {
                rotate(p);
                rotate(x);
            } else {
                rotate(x);
                rotate(x);
            }
        }
        return x;
    }

    /// Put predecessor @p q (the rightmost node of @p x's left subtree, so
    /// no right child) where @p x is, and @p x where @p q was.
    void swap_with_predecessor(GuestAddr x, GuestAddr q) {
        const bool x_root = is_root(x);
        const GuestAddr xp = parent(x);
        const GuestAddr xl = left(x);
        const GuestAddr xr = right(x);
        const GuestAddr qp = parent(q);
        const GuestAddr ql = left(q);
        if (qp == x) {
            // q is x's left child.
            set_left(q, x);
            set_parent(x, q);
        } else {
            set_left(q, xl);
            set_parent(xl, q);
            set_right(qp, x);
            set_parent(x, qp);
        }
        set_right(q, xr);
        if (xr != 0) set_parent(xr, q);
        set_left(x, ql);
        if (ql != 0) set_parent(ql, x);
        set_right(x, 0);
        if (x_root) {
            set_parent(q, q);
            set_root(q);
        } else {
            set_parent(q, xp);
            replace_child(xp, x, q);
        }
    }

    /// Unlink @p x from the tree; returns the new root.
    GuestAddr remove(GuestAddr x) {
        if (left(x) != 0 && right(x) != 0) {
            GuestAddr q = left(x);
            while (!failed && right(q) != 0) q = right(q);
            swap_with_predecessor(x, q);
        }
        const GuestAddr child = left(x) != 0 ? left(x) : right(x);
        if (is_root(x)) {
            if (child != 0) set_parent(child, child);
            return child;
        }
        const GuestAddr p = parent(x);
        replace_child(p, x, child);
        if (child != 0) set_parent(child, p);
        return splay(p);
    }

    GuestAddr leftmost(GuestAddr n) {
        while (!failed && left(n) != 0) n = left(n);
        return n;
    }

    /// In-order successor without splaying (0 past the last).
    GuestAddr successor(GuestAddr n) {
        if (right(n) != 0) return leftmost(right(n));
        GuestAddr x = n;
        while (!failed && !is_root(x) && right(parent(x)) == x) x = parent(x);
        if (failed || is_root(x)) return 0;
        return parent(x);
    }

    // Insertion-order list.
    void insert_tail(GuestAddr entry) {
        const GuestAddr head = t + L.list;
        const GuestAddr tail = rd(head + ps);
        wr(entry, head);
        wr(entry + ps, tail);
        wr(tail, entry);
        wr(head + ps, entry);
    }
    void remove_entry(GuestAddr entry) {
        const GuestAddr flink = rd(entry);
        const GuestAddr blink = rd(entry + ps);
        wr(blink, flink);
        wr(flink + ps, blink);
    }
};

// VOID RtlInitializeGenericTable(PRTL_GENERIC_TABLE, PRTL_GENERIC_COMPARE_ROUTINE,
// PRTL_GENERIC_ALLOCATE_ROUTINE, PRTL_GENERIC_FREE_ROUTINE, PVOID TableContext)
void rtl_initialize_generic_table(Marshaler& m, RtlStaplesCtx& c) {
    Table tb(m, c, m.arg_ptr(0));
    const GuestAddr head = tb.t + tb.L.list;
    tb.wr(tb.t + tb.L.root, 0);
    tb.wr(head, head);
    tb.wr(head + tb.ps, head);
    tb.wr(tb.t + tb.L.ordered, head);
    tb.wr32(tb.t + tb.L.which, 0);
    tb.wr32(tb.t + tb.L.count, 0);
    tb.wr(tb.t + tb.L.compare, m.arg_ptr(1));
    tb.wr(tb.t + tb.L.allocate, m.arg_ptr(2));
    tb.wr(tb.t + tb.L.free, m.arg_ptr(3));
    tb.wr(tb.t + tb.L.context, m.arg_ptr(4));
}

// PVOID RtlInsertElementGenericTable(PRTL_GENERIC_TABLE, PVOID Buffer,
// CLONG BufferSize, PBOOLEAN NewElement)
void rtl_insert_element_generic_table(Marshaler& m, RtlStaplesCtx& c) {
    Table tb(m, c, m.arg_ptr(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 size = static_cast<u32>(m.arg(2));
    const GuestAddr new_element = m.arg_ptr(3);
    const auto set_new = [&](bool v) {
        if (new_element != 0 && !tb.failed && m.write_u8(new_element, v ? 1 : 0).is_err()) {
            tb.failed = true;
            fault(m, true, new_element);
        }
    };
    const Table::Found f = tb.find(buffer);
    if (tb.failed) return;
    if (f.node != 0) {
        tb.set_root(tb.splay(f.node));
        set_new(false);
        if (!tb.failed) m.set_return(tb.data(f.node));
        return;
    }
    const auto block = tb.call(tb.L.allocate, u64{size} + tb.L.element_header);
    if (!block) return;
    const GuestAddr n = tb.x64 ? static_cast<GuestAddr>(*block) : static_cast<GuestAddr>(*block & 0xFFFFFFFFu);
    if (n == 0) {
        set_new(false);
        m.set_return(0);
        return;
    }
    tb.set_left(n, 0);
    tb.set_right(n, 0);
    if (f.last == 0) {
        tb.set_parent(n, n);
    } else {
        tb.set_parent(n, f.last);
        if (f.go_left) tb.set_left(f.last, n);
        else tb.set_right(f.last, n);
    }
    tb.insert_tail(tb.list_entry(n));
    if (tb.failed) return;
    if (size != 0) {
        std::vector<u8> bytes(size);
        if (m.memory().read_bytes(buffer, bytes.data(), size).is_err()) { fault(m, false, buffer); return; }
        if (m.memory().write_bytes(tb.data(n), bytes.data(), size).is_err()) { fault(m, true, tb.data(n)); return; }
    }
    tb.wr32(tb.t + tb.L.count, tb.rd32(tb.t + tb.L.count) + 1);
    tb.set_root(tb.splay(n));
    set_new(true);
    if (!tb.failed) m.set_return(tb.data(n));
}

// PVOID RtlLookupElementGenericTable(PRTL_GENERIC_TABLE, PVOID Buffer)
void rtl_lookup_element_generic_table(Marshaler& m, RtlStaplesCtx& c) {
    Table tb(m, c, m.arg_ptr(0));
    const Table::Found f = tb.find(m.arg_ptr(1));
    if (tb.failed) return;
    if (f.node == 0) {
        m.set_return(0);
        return;
    }
    tb.set_root(tb.splay(f.node));
    if (!tb.failed) m.set_return(tb.data(f.node));
}

// BOOLEAN RtlDeleteElementGenericTable(PRTL_GENERIC_TABLE, PVOID Buffer)
void rtl_delete_element_generic_table(Marshaler& m, RtlStaplesCtx& c) {
    Table tb(m, c, m.arg_ptr(0));
    const Table::Found f = tb.find(m.arg_ptr(1));
    if (tb.failed) return;
    if (f.node == 0) {
        m.set_return(0);
        return;
    }
    tb.remove_entry(tb.list_entry(f.node));
    tb.set_root(tb.remove(f.node));
    tb.wr32(tb.t + tb.L.count, tb.rd32(tb.t + tb.L.count) - 1);
    if (tb.failed) return;
    (void)tb.call(tb.L.free, f.node);
    if (!tb.failed) m.set_return(1);
}

// PVOID RtlEnumerateGenericTableWithoutSplaying(PRTL_GENERIC_TABLE,
// PVOID* RestartKey)
void rtl_enumerate_generic_table_without_splaying(Marshaler& m, RtlStaplesCtx& c) {
    Table tb(m, c, m.arg_ptr(0));
    const GuestAddr restart_ptr = m.arg_ptr(1);
    const GuestAddr root = tb.root();
    if (tb.failed) return;
    if (root == 0) {
        m.set_return(0);
        return;
    }
    const GuestAddr restart = tb.rd(restart_ptr);
    if (tb.failed) return;
    const GuestAddr next = restart == 0 ? tb.leftmost(root) : tb.successor(restart);
    if (tb.failed) return;
    if (next == 0) {
        m.set_return(0);
        return;
    }
    tb.wr(restart_ptr, next);
    if (!tb.failed) m.set_return(tb.data(next));
}

constexpr ExportRow<RtlStaplesCtx> kGenericTableRows[] = {
    row<RtlStaplesCtx, rtl_initialize_generic_table>("RtlInitializeGenericTable", 0, 20),
    row<RtlStaplesCtx, rtl_insert_element_generic_table>("RtlInsertElementGenericTable", 0, 16),
    row<RtlStaplesCtx, rtl_lookup_element_generic_table>("RtlLookupElementGenericTable", 0, 8),
    row<RtlStaplesCtx, rtl_delete_element_generic_table>("RtlDeleteElementGenericTable", 0, 8),
    row<RtlStaplesCtx, rtl_enumerate_generic_table_without_splaying>(
        "RtlEnumerateGenericTableWithoutSplaying", 0, 8),
};

}  // namespace

std::span<const ExportRow<RtlStaplesCtx>> rtl_staples::generic_table_rows() {
    return kGenericTableRows;
}

}  // namespace vitreo::winapi::ntdll
