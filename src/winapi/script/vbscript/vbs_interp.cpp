// SPDX-License-Identifier: LGPL-2.1-only
/// @file vbs_interp.cpp
/// @brief The VBScript interpreter: statements, expressions, calls, name
/// resolution, On Error Resume Next (vbs_interp.hpp).
///
/// Behaviour the Language Reference leaves open is measured with cscript
/// (tools/oracle_probe/vbscript/scripts): procs.vbs (ByRef of variables and
/// array elements, parentheses forcing ByVal, argument evaluation order),
/// errors.vbs (an error in a callee without a handler abandons the caller's
/// whole statement; an error in an If condition or a For header continues
/// with the next statement inside the block; Err persists after the
/// procedure that raised it returns), arrays.vbs (fixed arrays, Preserve,
/// Erase, element locking), classes.vbs, dynamic.vbs.

#include "winapi/script/vbscript/vbs_interp.hpp"
#include "winapi/script/vbscript/vbs_parser.hpp"
#include "winapi/script/vbscript/vbs_hostobj.hpp"

#include <cmath>
#include <cstring>

namespace vitreo::winapi::vbscript {

namespace {

/// InterruptScriptThread unwinds the running script with this.
struct Interrupted {};

constexpr int kMaxDepth = 2000;

[[nodiscard]] Value strip(Value v) {
    v.literal = false;
    return v;
}

/// Copy for value semantics: arrays are copied, objects stay shared.
[[nodiscard]] Value copy_value(const Value& v) {
    Value c = v;
    c.literal = false;
    if (c.arr) c.arr = c.arr->clone();
    return c;
}

struct ArrayLock {
    std::vector<ArrayRef>& locks;
    ~ArrayLock() {
        for (auto& a : locks)
            if (a) --a->locks;
    }
};

}  // namespace

HRESULT excep_from(const ScriptError& e, ExcepInfo& ex) {
    ex = ExcepInfo{};
    ex.description = e.description;
    ex.source = e.source;
    ex.help_file = e.help_file;
    ex.help_context = e.help_context;
    ex.scode = e.hresult();
    return hr::DISP_E_EXCEPTION;
}

// ---- Engine ----------------------------------------------------------------------

Engine::Impl::Impl(EngineHost& h) : host(h) {
    lcid = host.user_lcid();
    locale = host.locale(lcid);
    globals.global = true;
}

Engine::Engine(EngineHost& host) : m_(std::make_unique<Impl>(host)) {
    m_->err_object = make_err_object(*m_);
    m_->global_obj = make_global_object(*m_);
}

Engine::~Engine() { close(); }

EngineHost& Engine::host() { return m_->host; }

void Engine::add_named_item(const std::u16string& name, u32 flags, std::function<ObjectRef()> resolve) {
    auto item = std::make_shared<NamedItem>();
    item->name = name;
    item->flags = flags;
    item->resolve = std::move(resolve);
    for (auto& it : m_->items) {
        if (iequals(it->name, name)) {
            it = item;
            return;
        }
    }
    m_->items.push_back(std::move(item));
}

bool Engine::has_named_item(const std::u16string& name) const {
    for (auto& it : m_->items)
        if (iequals(it->name, name)) return true;
    return false;
}

std::optional<ScriptError> Engine::add_code(std::u16string_view code, u32 first_line, u64 context) {
    std::shared_ptr<Program> prog;
    try {
        prog = parse_program(code, first_line, context);
    } catch (ScriptError& e) {
        return e;
    }
    m_->register_program(prog);
    m_->pending.push_back(prog);
    return std::nullopt;
}

std::optional<ScriptError> Engine::run_pending() {
    while (!m_->pending.empty()) {
        auto prog = m_->pending.front();
        m_->pending.erase(m_->pending.begin());
        if (auto e = m_->run_program(*prog, m_->globals)) return e;
    }
    return std::nullopt;
}

std::optional<ScriptError> Engine::execute(std::u16string_view code, u32 first_line, u64 context) {
    if (auto e = add_code(code, first_line, context)) return e;
    return run_pending();
}

std::optional<ScriptError> Engine::evaluate(std::u16string_view code, u32 first_line, u64 context, Value& out) {
    ExprPtr expr;
    std::shared_ptr<Program> prog;
    try {
        prog = parse_expression(code, first_line, context, expr);
    } catch (ScriptError& e) {
        return e;
    }
    m_->programs.push_back(prog);
    try {
        out = strip(m_->eval(*expr, m_->globals));
    } catch (ScriptError& e) {
        if (e.line == 0) {
            e.line = expr->line;
            e.column = expr->column;
            e.context = context;
            if (!prog->lines.empty()) e.line_text = prog->lines[0];
        }
        return e;
    } catch (Interrupted&) {
        m_->interrupted = false;
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<ScriptError> Engine::parse_procedure(std::u16string_view code, std::u16string_view params,
                                                   std::u16string_view name, u32 first_line, u64 context,
                                                   ObjectRef& out) {
    // The body becomes "Function <anon>(<params>) ... End Function"; its
    // result is what the function assigns to its own name.
    const std::u16string fname = name.empty() ? u"VitreoAnonymousProcedure" + to_u16(std::to_string(m_->programs.size()))
                                              : std::u16string(name);
    std::u16string text = u"Function " + fname + u"(" + std::u16string(params) + u")\n";
    text += code;
    text += u"\nEnd Function\n";
    std::shared_ptr<Program> prog;
    try {
        prog = parse_program(text, first_line == 0 ? 0 : first_line - 1, context);
    } catch (ScriptError& e) {
        return e;
    }
    m_->programs.push_back(prog);
    for (auto& p : prog->procs) {
        if (iequals(p->name, fname)) {
            out = make_proc_ref(*m_, p);
            return std::nullopt;
        }
    }
    return runtime_error(err::InvalidCall);
}

ObjectRef Engine::global_object() { return m_->global_obj; }

std::optional<ScriptError> Engine::call(const std::u16string& name, Args& args, Value& result, bool& found) {
    auto it = m_->procs.find(fold(name));
    found = it != m_->procs.end();
    if (!found) return std::nullopt;
    auto proc = it->second;
    try {
        result = m_->call_proc(*proc, nullptr, args);
    } catch (ScriptError& e) {
        return e;
    } catch (Interrupted&) {
        m_->interrupted = false;
    }
    return std::nullopt;
}

Engine::CallStatus Engine::call_entry(const std::u16string& name, Value& result, ScriptError& error) {
    auto it = m_->procs.find(fold(name));
    if (it == m_->procs.end()) return CallStatus::NotFound;
    auto proc = it->second;
    if (!proc->params.empty()) return CallStatus::BadArgs;
    try {
        Args none;
        result = m_->call_proc(*proc, nullptr, none);
    } catch (ScriptError& e) {
        error = std::move(e);
        return CallStatus::Error;
    } catch (Interrupted&) {
        m_->interrupted = false;
    } catch (...) {
        error = runtime_error(51);  // Internal error
        return CallStatus::Error;
    }
    return CallStatus::Ok;
}

std::optional<i32> Engine::long_value(const Value& v) {
    try {
        Value x = v.is_object() ? argument_value(v) : v;
        if (x.is_empty()) return 0;
        return to_long(x, LocaleInfo::en_us());
    } catch (...) {
        return std::nullopt;
    }
}

void Engine::interrupt() { m_->interrupted = true; }

void Engine::close() {
    if (!m_) return;
    // Release globals (Class_Terminate runs for the last references).
    std::deque<Value> storage;
    storage.swap(m_->globals.storage);
    m_->globals.vars.clear();
    for (Value& v : storage) {
        try {
            v = Value{};
        } catch (...) {
        }
    }
    m_->items.clear();
    m_->pending.clear();
}

// ---- programs ----------------------------------------------------------------------

void Engine::Impl::register_program(const std::shared_ptr<Program>& prog) {
    programs.push_back(prog);
    for (auto& p : prog->procs) procs[fold(p->name)] = p;
    for (auto& c : prog->classes) classes[fold(c->name)] = c;
}

std::optional<ScriptError> Engine::Impl::run_program(const Program& prog, Frame& frame) {
    const Program* saved = current_program;
    current_program = &prog;
    frame.resume_next = false;
    frame.option_explicit = prog.option_explicit;
    std::optional<ScriptError> result;
    try {
        hoist(prog.body, frame);
        (void)exec_block(prog.body, frame);
    } catch (ScriptError& e) {
        if (e.context == 0) e.context = prog.context;
        result = std::move(e);
    } catch (Interrupted&) {
        interrupted = false;
    } catch (...) {
        result = runtime_error(51);  // Internal error: nothing escapes the engine
    }
    current_program = saved;
    return result;
}

// ---- statements -------------------------------------------------------------------

namespace {

void fill_position(ScriptError& e, const Stmt& s, const Frame& f, const Engine::Impl& eng) {
    if (e.line != 0) return;
    e.line = s.line;
    e.column = s.column;
    const u64 ctx = f.proc != nullptr ? f.proc->context
                                      : (eng.current_program != nullptr ? eng.current_program->context : 0);
    e.context = ctx;
    for (auto it = eng.programs.rbegin(); it != eng.programs.rend(); ++it) {
        const Program& p = **it;
        if (p.context != ctx) continue;
        if (s.line >= p.first_line && s.line - p.first_line < p.lines.size()) {
            e.line_text = p.lines[s.line - p.first_line];
            break;
        }
    }
}

}  // namespace

Flow Engine::Impl::exec_block(const Block& block, Frame& f) {
    for (const StmtPtr& s : block) {
        const Flow flow = exec(*s, f);
        if (flow != Flow::Normal) return flow;
    }
    return Flow::Normal;
}

Flow Engine::Impl::exec(const Stmt& s, Frame& f) {
    if (interrupted) throw Interrupted{};
    try {
        return exec_inner(s, f);
    } catch (ScriptError& e) {
        fill_position(e, s, f, *this);
        if (!f.resume_next) throw;
        err.set(e);
        return Flow::Normal;
    }
}

void Engine::Impl::hoist(const Block& block, Frame& f) {
    for (const StmtPtr& sp : block) {
        const Stmt& s = *sp;
        switch (s.kind) {
        case StmtKind::Dim:
            for (const DimItem& d : s.dims) dim(d, f, true);
            break;
        case StmtKind::Const:
            for (const auto& [name, expr] : s.consts) {
                const std::u16string key = fold(name);
                if (f.vars.count(key) != 0) continue;
                Value v = eval(*expr, f);
                v.literal = true;
                Value* p = f.own(key, std::move(v));
                f.vars[key].is_const = true;
                (void)p;
            }
            break;
        case StmtKind::If:
            for (const Block& b : s.blocks) hoist(b, f);
            break;
        case StmtKind::Select:
            for (const CaseClause& c : s.cases) hoist(c.body, f);
            break;
        case StmtKind::For: case StmtKind::ForEach: case StmtKind::Do: case StmtKind::While: case StmtKind::With:
            for (const Block& b : s.blocks) hoist(b, f);
            break;
        default:
            break;
        }
    }
}

void Engine::Impl::dim(const DimItem& d, Frame& f, bool hoisting) {
    const std::u16string key = fold(d.name);
    if (f.vars.count(key) != 0) return;
    (void)hoisting;
    Value v;
    if (d.is_array) {
        if (d.bounds.empty()) {
            auto a = std::make_shared<SafeArray>();
            v = Value::array(a);
        } else {
            std::vector<SafeArray::Bound> dims;
            for (const ExprPtr& b : d.bounds) {
                const i32 ub = to_long(eval_value(*b, f), locale);
                if (ub < -1) raise(err::Subscript);
                dims.push_back({0, static_cast<u32>(ub + 1)});
            }
            auto a = SafeArray::make(dims);
            a->fixed = true;
            v = Value::array(a);
        }
    }
    f.own(key, std::move(v));
}

Flow Engine::Impl::exec_inner(const Stmt& s, Frame& f) {
    switch (s.kind) {
    case StmtKind::Nop:
        return Flow::Normal;
    case StmtKind::Dim:
        for (const DimItem& d : s.dims) dim(d, f, false);
        return Flow::Normal;
    case StmtKind::Const:
        hoist(Block{}, f);
        for (const auto& [name, expr] : s.consts) {
            const std::u16string key = fold(name);
            if (f.vars.count(key) != 0) continue;
            Value v = eval(*expr, f);
            v.literal = true;
            f.own(key, std::move(v));
            f.vars[key].is_const = true;
        }
        return Flow::Normal;
    case StmtKind::ReDim:
        redim(s, f);
        return Flow::Normal;
    case StmtKind::Assign:
        assign(*s.target, *s.value, f, false);
        return Flow::Normal;
    case StmtKind::Set:
        assign(*s.target, *s.value, f, true);
        return Flow::Normal;
    case StmtKind::CallStmt:
        return call_statement(s, f);
    case StmtKind::If: {
        const usize n = s.conds.size();
        for (usize k = 0; k < n; ++k) {
            bool take;
            try {
                take = truthy(eval_value(*s.conds[k], f));
            } catch (ScriptError& e) {
                // Resume Next continues with the statement after the If
                // header: the first one of its block (measured).
                fill_position(e, s, f, *this);
                if (!f.resume_next) throw;
                err.set(e);
                take = true;
            }
            if (take) return exec_block(s.blocks[k], f);
        }
        if (s.has_else) return exec_block(s.blocks.back(), f);
        return Flow::Normal;
    }
    case StmtKind::Select: {
        Value test;
        bool failed = false;
        try {
            test = strip(eval_value(*s.value, f));
        } catch (ScriptError& e) {
            fill_position(e, s, f, *this);
            if (!f.resume_next) throw;
            err.set(e);
            failed = true;
        }
        for (const CaseClause& c : s.cases) {
            bool take = c.values.empty() || failed;
            for (usize k = 0; !take && k < c.values.size(); ++k) {
                Value cv = eval_value(*c.values[k], f);
                take = truthy(compare(Op::Eq, test, cv));
            }
            if (take) return exec_block(c.body, f);
        }
        return Flow::Normal;
    }
    case StmtKind::For:
        return for_loop(s, f);
    case StmtKind::ForEach:
        return for_each(s, f);
    case StmtKind::Do: {
        for (;;) {
            if (!s.test_after && s.value) {
                bool v;
                try {
                    v = truthy(eval_value(*s.value, f));
                } catch (ScriptError& e) {
                    fill_position(e, s, f, *this);
                    if (!f.resume_next) throw;
                    err.set(e);
                    v = !s.until;
                }
                if (s.until ? v : !v) break;
            }
            const Flow flow = exec_block(s.blocks[0], f);
            if (flow == Flow::ExitDo) break;
            if (flow != Flow::Normal) return flow;
            if (s.test_after) {
                const bool v = truthy(eval_value(*s.value, f));
                if (s.until ? v : !v) break;
            }
            if (interrupted) throw Interrupted{};
        }
        return Flow::Normal;
    }
    case StmtKind::While: {
        for (;;) {
            bool v;
            try {
                v = truthy(eval_value(*s.value, f));
            } catch (ScriptError& e) {
                fill_position(e, s, f, *this);
                if (!f.resume_next) throw;
                err.set(e);
                v = true;
            }
            if (!v) break;
            const Flow flow = exec_block(s.blocks[0], f);
            if (flow != Flow::Normal) return flow;
            if (interrupted) throw Interrupted{};
        }
        return Flow::Normal;
    }
    case StmtKind::Exit:
        switch (s.exit) {
        case ExitKind::Do: return Flow::ExitDo;
        case ExitKind::For: return Flow::ExitFor;
        default: return Flow::ExitProc;
        }
    case StmtKind::With: {
        Value obj = eval(*s.target, f);
        f.with.push_back(obj);
        struct Pop {
            Frame& f;
            ~Pop() { f.with.pop_back(); }
        } pop{f};
        return exec_block(s.blocks[0], f);
    }
    case StmtKind::OnErrorResume:
        f.resume_next = true;
        err.clear();
        return Flow::Normal;
    case StmtKind::OnErrorGoto0:
        f.resume_next = false;
        err.clear();
        return Flow::Normal;
    case StmtKind::Erase:
        for (const DimItem& d : s.dims) {
            const std::u16string key = fold(d.name);
            Slot* slot = find_var(key, f);
            if (slot == nullptr) {
                if (f.option_explicit) raise(err::VariableUndefined, d.name);
                raise(err::TypeMismatch, d.name);
            }
            Value& v = *slot->v;
            if (!v.is_array() || !v.arr) raise(err::TypeMismatch, d.name);
            if (v.arr->locks > 0) raise(err::ArrayLocked, d.name);
            if (v.arr->fixed) {
                for (Value& e : v.arr->data) e = Value{};
            } else {
                auto a = std::make_shared<SafeArray>();
                v.arr = a;
            }
        }
        return Flow::Normal;
    case StmtKind::Randomize:
        return Flow::Normal;
    }
    return Flow::Normal;
}

void Engine::Impl::redim(const Stmt& s, Frame& f) {
    for (const DimItem& d : s.dims) {
        const std::u16string key = fold(d.name);
        Slot* slot = find_var(key, f);
        if (slot == nullptr) {
            // ReDim declares a dynamic array where none exists.
            Frame& target = f.global ? f : f;
            target.own(key);
            slot = find_var(key, f);
        }
        if (slot->is_const) raise(err::IllegalAssignment, d.name);
        std::vector<SafeArray::Bound> dims;
        for (const ExprPtr& b : d.bounds) {
            const i32 ub = to_long(eval_value(*b, f), locale);
            if (ub < -1) raise(err::Subscript);
            dims.push_back({0, static_cast<u32>(ub + 1)});
        }
        Value& v = *slot->v;
        // Preserve checks the dimensions first (measured: a fixed array
        // whose first dimension changes is error 9, not 10).
        if (s.preserve && v.is_array() && v.arr && !v.arr->dims.empty()) {
            const SafeArray& old = *v.arr;
            if (old.dims.size() != dims.size()) raise(err::Subscript);
            for (usize k = 0; k + 1 < dims.size(); ++k)
                if (old.dims[k].count != dims[k].count || old.dims[k].lbound != dims[k].lbound) raise(err::Subscript);
        }
        if (v.is_array() && v.arr) {
            if (v.arr->fixed || v.arr->locks > 0) raise(err::ArrayLocked);
        }
        auto fresh = SafeArray::make(dims);
        if (s.preserve && v.is_array() && v.arr && !v.arr->dims.empty()) {
            const SafeArray& old = *v.arr;
            // The last subscript varies slowest: whole blocks are kept.
            usize block = 1;
            for (usize k = 0; k + 1 < dims.size(); ++k) block *= dims[k].count;
            const usize keep = block * std::min(old.dims.back().count, dims.back().count);
            for (usize k = 0; k < keep && k < old.data.size(); ++k) fresh->data[k] = old.data[k];
        }
        v = Value::array(fresh);
    }
}

Flow Engine::Impl::for_loop(const Stmt& s, Frame& f) {
    const Expr& var = *s.target;
    const std::u16string key = fold(var.name);
    Slot* slot = find_var(key, f);
    if (slot == nullptr) {
        if (f.option_explicit) raise(err::VariableUndefined, var.name);
        slot = declare_implicit(key, var.name, f);
    }
    if (slot->is_const) raise(err::IllegalAssignment, var.name);
    Value start, end, step = Value::i2(1);
    try {
        start = strip(eval_value(*s.value, f));
        end = strip(eval_value(*s.to, f));
        if (s.step) step = strip(eval_value(*s.step, f));
        (void)to_r8(start, locale);
        (void)to_r8(end, locale);
        (void)to_r8(step, locale);
    } catch (ScriptError& e) {
        fill_position(e, s, f, *this);
        if (!f.resume_next) throw;
        // Resume Next enters the body once; its Next then fails with
        // "For loop not initialized" (measured).
        err.set(e);
        const Flow flow = exec_block(s.blocks[0], f);
        if (flow == Flow::ExitFor) return Flow::Normal;
        if (flow != Flow::Normal) return flow;
        raise(err::ForNotInitialized);
    }
    *slot->v = start;
    const double endd = to_r8(end, locale);
    const double stepd = to_r8(step, locale);
    for (;;) {
        slot = find_var(key, f);
        const double cur = to_r8(*slot->v, locale);
        if (stepd >= 0 ? cur > endd : cur < endd) break;
        const Flow flow = exec_block(s.blocks[0], f);
        if (flow == Flow::ExitFor) break;
        if (flow != Flow::Normal) return flow;
        slot = find_var(key, f);
        *slot->v = strip(binary(Op::Add, *slot->v, step));
        if (interrupted) throw Interrupted{};
    }
    return Flow::Normal;
}

Flow Engine::Impl::for_each(const Stmt& s, Frame& f) {
    const Expr& var = *s.target;
    const std::u16string key = fold(var.name);
    Value coll = eval(*s.value, f);
    auto store = [&](Value v) {
        Slot* slot = find_var(key, f);
        if (slot == nullptr) {
            if (f.option_explicit) raise(err::VariableUndefined, var.name);
            slot = declare_implicit(key, var.name, f);
        }
        if (slot->is_const) raise(err::IllegalAssignment, var.name);
        *slot->v = strip(std::move(v));
    };
    if (coll.is_array()) {
        if (!coll.arr || coll.arr->dims.empty()) return Flow::Normal;
        ArrayRef snapshot = coll.arr;
        ++snapshot->locks;
        struct Unlock {
            ArrayRef a;
            ~Unlock() { --a->locks; }
        } unlock{snapshot};
        for (usize k = 0; k < snapshot->data.size(); ++k) {
            store(copy_value(snapshot->data[k]));
            const Flow flow = exec_block(s.blocks[0], f);
            if (flow == Flow::ExitFor) break;
            if (flow != Flow::Normal) return flow;
        }
        return Flow::Normal;
    }
    if (!coll.is_object()) raise(err::NotACollection);
    if (!coll.obj) raise(err::ObjectRequired, describe(*s.value));
    Value enumv;
    Args none;
    ExcepInfo ex;
    HRESULT h = coll.obj->invoke(DISPID_NEWENUM, DISPATCH_METHOD | DISPATCH_PROPERTYGET, none, &enumv, ex);
    if (hr::failed(h) || !enumv.is_object() || !enumv.obj || enumv.obj->as_enumerator() == nullptr) {
        if (h == hr::DISP_E_EXCEPTION) raise(com_error(h, &ex));
        raise(err::NotACollection);
    }
    ObjectRef keep = enumv.obj;
    Enumerator* en = keep->as_enumerator();
    for (;;) {
        Value item;
        const HRESULT nh = en->next(item);
        if (nh != hr::S_OK) {
            if (hr::failed(nh)) raise(com_error(nh, nullptr));
            break;
        }
        store(std::move(item));
        const Flow flow = exec_block(s.blocks[0], f);
        if (flow == Flow::ExitFor) break;
        if (flow != Flow::Normal) return flow;
        if (interrupted) throw Interrupted{};
    }
    return Flow::Normal;
}

Flow Engine::Impl::call_statement(const Stmt& s, Frame& f) {
    const Expr& t = *s.target;
    if (s.call_keyword) {
        // Call name(args) / Call obj.m(args): the target carries its args.
        if (t.kind == ExprKind::Call) {
            (void)index_or_call(t, f, true);
            return Flow::Normal;
        }
        if (t.kind == ExprKind::Name) {
            (void)call_name(t, t.name, nullptr, f, true, false);
            return Flow::Normal;
        }
        if (t.kind == ExprKind::Member) {
            Value base = eval(*t.a, f);
            (void)call_member(t, base, t.name, nullptr, f, DISPATCH_METHOD, describe(t));
            return Flow::Normal;
        }
        (void)eval(t, f);
        return Flow::Normal;
    }
    const std::vector<ExprPtr>* args = &s.args;
    switch (t.kind) {
    case ExprKind::Name:
        (void)call_name(t, t.name, args, f, true, false);
        return Flow::Normal;
    case ExprKind::Member: {
        Value base = eval(*t.a, f);
        (void)call_member(t, base, t.name, args, f, DISPATCH_METHOD, describe(t));
        return Flow::Normal;
    }
    case ExprKind::WithMember: {
        if (f.with.empty()) raise(err::InvalidReference);
        Value base = f.with.back();
        (void)call_member(t, base, t.name, args, f, DISPATCH_METHOD, t.name);
        return Flow::Normal;
    }
    case ExprKind::Call: {
        // x(1).m args / f(1) 2: the callee's value, then a default call.
        Value callee = index_or_call(t, f, false);
        if (!callee.is_object()) raise(err::TypeMismatch, describe(t));
        if (!callee.obj) raise(err::ObjectRequired, describe(t));
        std::vector<Value> temps;
        Args a;
        std::vector<ArrayRef> locks;
        ArrayLock guard{locks};
        eval_args(*args, f, temps, a, locks);
        (void)invoke_object(callee.obj, DISPID_VALUE, DISPATCH_METHOD, a, describe(t));
        return Flow::Normal;
    }
    case ExprKind::Me: {
        Value me = eval(t, f);
        std::vector<Value> temps;
        Args a;
        std::vector<ArrayRef> locks;
        ArrayLock guard{locks};
        eval_args(*args, f, temps, a, locks);
        (void)invoke_object(me.obj, DISPID_VALUE, DISPATCH_METHOD, a, u"Me");
        return Flow::Normal;
    }
    default:
        (void)eval(t, f);
        return Flow::Normal;
    }
}

// ---- assignment -----------------------------------------------------------------

void Engine::Impl::assign(const Expr& target, const Expr& value_expr, Frame& f, bool set) {
    Value v;
    if (set) {
        v = eval(value_expr, f);
        if (!v.is_object()) raise(err::ObjectRequired, describe(value_expr));
    } else {
        v = eval(value_expr, f);
        if (v.is_object()) v = default_value(v, describe(value_expr));
    }
    assign_value(target, strip(std::move(v)), f, set);
}

void Engine::Impl::assign_value(const Expr& target, Value v, Frame& f, bool set) {
    const u16 put = set ? DISPATCH_PROPERTYPUTREF : DISPATCH_PROPERTYPUT;
    switch (target.kind) {
    case ExprKind::Name: {
        const std::u16string key = fold(target.name);
        Slot* slot = find_var(key, f);
        if (slot != nullptr) {
            if (slot->is_const) raise(err::IllegalAssignment, target.name);
            *slot->v = v.is_array() ? copy_value(v) : std::move(v);
            return;
        }
        if (f.me != nullptr && f.me->has_proc(key)) {
            const Proc* p = f.me->proc(key, set ? ProcKind::PropertySet : ProcKind::PropertyLet);
            if (p == nullptr) raise(set ? err::ObjectRequired : err::IllegalAssignment, target.name);
            Value arg = std::move(v);
            Args a;
            a.values.push_back(&arg);
            a.byref.push_back(false);
            (void)call_proc(*p, f.me, a);
            return;
        }
        ObjectRef gobj;
        i32 gid = 0;
        if (find_item(key) == nullptr && global_member(target.name, gobj, gid)) {
            Value arg = std::move(v);
            Args a;
            a.values.push_back(&arg);
            a.byref.push_back(false);
            (void)invoke_object(gobj, gid, put, a, target.name);
            return;
        }
        if (find_item(key) != nullptr || procs.count(key) != 0) raise(err::IllegalAssignment, target.name);
        if (f.option_explicit) raise(err::VariableUndefined, target.name);
        slot = declare_implicit(key, target.name, f);
        *slot->v = v.is_array() ? copy_value(v) : std::move(v);
        return;
    }
    case ExprKind::Member:
    case ExprKind::WithMember: {
        Value base;
        if (target.kind == ExprKind::Member) {
            base = eval(*target.a, f);
        } else {
            if (f.with.empty()) raise(err::InvalidReference);
            base = f.with.back();
        }
        const std::u16string detail = target.kind == ExprKind::Member ? describe(*target.a) : std::u16string(u"");
        if (!base.is_object() || !base.obj) raise(err::ObjectRequired, detail);
        // A class instance reached through Me: its private members too.
        if (auto* ci = base.obj->as_class_instance(); ci != nullptr && ci == f.me) {
            const std::u16string key = fold(target.name);
            if (Value* fld = ci->field(key)) {
                *fld = v.is_array() ? copy_value(v) : std::move(v);
                return;
            }
            if (const Proc* p = ci->proc(key, set ? ProcKind::PropertySet : ProcKind::PropertyLet)) {
                Value arg = std::move(v);
                Args a;
                a.values.push_back(&arg);
                a.byref.push_back(false);
                (void)call_proc(*p, ci, a);
                return;
            }
        }
        Value arg = std::move(v);
        Args a;
        a.values.push_back(&arg);
        a.byref.push_back(false);
        (void)invoke_name(base.obj, target.name, put, a, describe(target));
        return;
    }
    case ExprKind::Call: {
        const Expr& callee = *target.a;
        std::vector<Value> temps;
        Args a;
        std::vector<ArrayRef> locks;
        ArrayLock guard{locks};
        if (callee.kind == ExprKind::Name) {
            const std::u16string key = fold(callee.name);
            Slot* slot = find_var(key, f);
            if (slot != nullptr) {
                Value& cur = *slot->v;
                if (cur.is_array()) {
                    eval_args(target.args, f, temps, a, locks);
                    Value* cell = array_slot(cur.arr, a);
                    *cell = v.is_array() ? copy_value(v) : std::move(v);
                    return;
                }
                if (cur.is_object() && cur.obj) {
                    ObjectRef obj = cur.obj;
                    eval_args(target.args, f, temps, a, locks);
                    Value arg = std::move(v);
                    a.values.push_back(&arg);
                    a.byref.push_back(false);
                    (void)invoke_object(obj, DISPID_VALUE, put, a, callee.name);
                    return;
                }
                raise(err::TypeMismatch, callee.name);
            }
            if (f.me != nullptr && f.me->has_proc(key)) {
                const Proc* p = f.me->proc(key, set ? ProcKind::PropertySet : ProcKind::PropertyLet);
                if (p == nullptr) raise(err::IllegalAssignment, callee.name);
                eval_args(target.args, f, temps, a, locks);
                Value arg = std::move(v);
                a.values.push_back(&arg);
                a.byref.push_back(false);
                (void)call_proc(*p, f.me, a);
                return;
            }
            if (NamedItem* item = find_item(key)) {
                ObjectRef obj = item->get();
                if (!obj) raise(err::ObjectRequired, callee.name);
                eval_args(target.args, f, temps, a, locks);
                Value arg = std::move(v);
                a.values.push_back(&arg);
                a.byref.push_back(false);
                (void)invoke_object(obj, DISPID_VALUE, put, a, callee.name);
                return;
            }
            ObjectRef gobj;
            i32 gid = 0;
            if (global_member(callee.name, gobj, gid)) {
                eval_args(target.args, f, temps, a, locks);
                Value arg = std::move(v);
                a.values.push_back(&arg);
                a.byref.push_back(false);
                (void)invoke_object(gobj, gid, put, a, callee.name);
                return;
            }
            if (f.option_explicit) raise(err::VariableUndefined, callee.name);
            raise(err::TypeMismatch, callee.name);
        }
        if (callee.kind == ExprKind::Member || callee.kind == ExprKind::WithMember) {
            Value base;
            if (callee.kind == ExprKind::Member) {
                base = eval(*callee.a, f);
            } else {
                if (f.with.empty()) raise(err::InvalidReference);
                base = f.with.back();
            }
            if (!base.is_object() || !base.obj)
                raise(err::ObjectRequired, callee.kind == ExprKind::Member ? describe(*callee.a) : u"");
            if (auto* ci = base.obj->as_class_instance(); ci != nullptr && ci == f.me) {
                const std::u16string key = fold(callee.name);
                if (Value* fld = ci->field(key)) {
                    if (!fld->is_array()) raise(err::TypeMismatch, callee.name);
                    eval_args(target.args, f, temps, a, locks);
                    *array_slot(fld->arr, a) = v.is_array() ? copy_value(v) : std::move(v);
                    return;
                }
                if (const Proc* p = ci->proc(key, set ? ProcKind::PropertySet : ProcKind::PropertyLet)) {
                    eval_args(target.args, f, temps, a, locks);
                    Value arg = std::move(v);
                    a.values.push_back(&arg);
                    a.byref.push_back(false);
                    (void)call_proc(*p, ci, a);
                    return;
                }
            }
            eval_args(target.args, f, temps, a, locks);
            Value arg = std::move(v);
            a.values.push_back(&arg);
            a.byref.push_back(false);
            (void)invoke_name(base.obj, callee.name, put, a, describe(callee));
            return;
        }
        // f(1)(2) = v: the inner value's default member.
        Value inner = eval(callee, f);
        if (inner.is_array()) {
            eval_args(target.args, f, temps, a, locks);
            *array_slot(inner.arr, a) = std::move(v);
            return;
        }
        if (!inner.is_object() || !inner.obj) raise(err::ObjectRequired, describe(callee));
        eval_args(target.args, f, temps, a, locks);
        Value arg = std::move(v);
        a.values.push_back(&arg);
        a.byref.push_back(false);
        (void)invoke_object(inner.obj, DISPID_VALUE, put, a, describe(callee));
        return;
    }
    default:
        raise(err::IllegalAssignment);
    }
}

// ---- expressions ----------------------------------------------------------------

std::u16string Engine::Impl::describe(const Expr& e) const {
    switch (e.kind) {
    case ExprKind::Name: return e.name;
    case ExprKind::Member: return e.a ? describe(*e.a) + u"." + e.name : e.name;
    case ExprKind::WithMember: return e.name;
    case ExprKind::Call: return e.a ? describe(*e.a) : u"";
    case ExprKind::Me: return u"Me";
    case ExprKind::Paren: return e.a ? describe(*e.a) : u"";
    case ExprKind::Literal: return value_detail(e.value);
    default: return {};
    }
}

Value Engine::Impl::eval_value(const Expr& e, Frame& f) {
    Value v = eval(e, f);
    if (v.is_object()) {
        const bool lit = v.literal;
        v = default_value(v, describe(e));
        v.literal = lit;
    }
    return v;
}

Value Engine::Impl::default_value(const Value& v, std::u16string_view detail) {
    if (!v.is_object()) return v;
    Value cur = v;
    for (int guard = 0; cur.is_object() && guard < 8; ++guard) {
        if (!cur.obj) raise(err::ObjectNotSet, std::u16string(detail));
        Args none;
        Value r;
        ExcepInfo ex;
        const HRESULT h = cur.obj->invoke(DISPID_VALUE, DISPATCH_METHOD | DISPATCH_PROPERTYGET, none, &r, ex);
        if (hr::failed(h)) {
            if (h == hr::DISP_E_MEMBERNOTFOUND || h == hr::DISP_E_UNKNOWNNAME || h == hr::DISP_E_BADPARAMCOUNT)
                raise(err::NoSuchMember, std::u16string(detail));
            raise(com_error(h, &ex, std::u16string(detail)));
        }
        cur = std::move(r);
    }
    return strip(std::move(cur));
}

Value Engine::Impl::eval(const Expr& e, Frame& f) {
    switch (e.kind) {
    case ExprKind::Literal:
        return e.value;
    case ExprKind::Name:
        return call_name(e, e.name, nullptr, f, false, false);
    case ExprKind::Call:
        return index_or_call(e, f, false);
    case ExprKind::Member: {
        Value base = eval(*e.a, f);
        return call_member(e, base, e.name, nullptr, f, DISPATCH_METHOD | DISPATCH_PROPERTYGET, describe(e));
    }
    case ExprKind::WithMember: {
        if (f.with.empty()) raise(err::InvalidReference);
        Value base = f.with.back();
        return call_member(e, base, e.name, nullptr, f, DISPATCH_METHOD | DISPATCH_PROPERTYGET, e.name);
    }
    case ExprKind::Unary: {
        Value a = eval_value(*e.a, f);
        Value r = unary(e.op, a);
        r.literal = a.literal && (e.op == Op::Neg || e.op == Op::Plus);
        return r;
    }
    case ExprKind::Binary: {
        if (e.op == Op::Is) {
            Value a = eval(*e.a, f);
            Value b = eval(*e.b, f);
            if (!a.is_object()) raise(err::ObjectRequired, describe(*e.a));
            if (!b.is_object()) raise(err::ObjectRequired, describe(*e.b));
            const void* ia = a.obj ? a.obj->identity() : nullptr;
            const void* ib = b.obj ? b.obj->identity() : nullptr;
            return Value::boolean(ia == ib);
        }
        Value a = eval_value(*e.a, f);
        Value b = eval_value(*e.b, f);
        switch (e.op) {
        case Op::Eq: case Op::Ne: case Op::Lt: case Op::Gt: case Op::Le: case Op::Ge:
            return compare(e.op, a, b);
        default:
            return binary(e.op, a, b);
        }
    }
    case ExprKind::Paren:
        return eval(*e.a, f);
    case ExprKind::New:
        return Value::object(new_instance(e.name));
    case ExprKind::Me:
        if (f.me != nullptr) {
            if (ObjectRef self = f.me->weak_from_this().lock()) return Value::object(self);
            // Class_Terminate: the instance is being destroyed.
            return Value::object(ObjectRef(f.me, [](Object*) {}));
        }
        return Value::object(global_obj);
    case ExprKind::Nothing:
        return Value::nothing();
    }
    return {};
}

Value* Engine::Impl::lvalue(const Expr& e, Frame& f, ArrayRef& locked) {
    if (e.kind == ExprKind::Name) {
        Slot* slot = find_var(fold(e.name), f);
        if (slot == nullptr || slot->is_const) return nullptr;
        return slot->v;
    }
    if (e.kind == ExprKind::Call && e.a && e.a->kind == ExprKind::Name) {
        Slot* slot = find_var(fold(e.a->name), f);
        if (slot == nullptr || !slot->v->is_array() || !slot->v->arr) return nullptr;
        ArrayRef arr = slot->v->arr;
        std::vector<Value> temps;
        temps.reserve(e.args.size());
        Args a;
        for (const ExprPtr& x : e.args) {
            if (!x) raise(err::Subscript);
            temps.push_back(eval_value(*x, f));
        }
        for (Value& t : temps) {
            a.values.push_back(&t);
            a.byref.push_back(false);
        }
        Value* cell = array_slot(arr, a);
        ++arr->locks;
        locked = arr;
        return cell;
    }
    return nullptr;
}

void Engine::Impl::eval_args(const std::vector<ExprPtr>& exprs, Frame& f, std::vector<Value>& temps, Args& args,
                             std::vector<ArrayRef>& locks) {
    temps.reserve(temps.size() + exprs.size() + 1);
    args.values.reserve(exprs.size() + 1);
    for (const ExprPtr& x : exprs) {
        if (!x) {
            temps.push_back(Value::missing());
            args.values.push_back(&temps.back());
            args.byref.push_back(false);
            continue;
        }
        ArrayRef locked;
        if (Value* ref = lvalue(*x, f, locked)) {
            if (locked) locks.push_back(locked);
            args.values.push_back(ref);
            args.byref.push_back(true);
            continue;
        }
        temps.push_back(eval(*x, f));
        args.values.push_back(&temps.back());
        args.byref.push_back(false);
    }
}

Value* Engine::Impl::array_slot(const ArrayRef& arr, Args& args) {
    if (!arr || arr->dims.empty()) raise(err::Subscript);
    std::vector<i32> subs;
    for (usize k = 0; k < args.size(); ++k) {
        const Value& v = args[k];
        Value d = v.is_object() ? default_value(v, u"") : v;
        if (d.is_null()) raise(err::TypeMismatch);
        subs.push_back(to_long(d, locale));
    }
    auto off = arr->offset(subs);
    if (!off) {
        std::u16string detail;
        for (usize k = 0; k < subs.size() && k < arr->dims.size(); ++k) {
            const i64 rel = static_cast<i64>(subs[k]) - arr->dims[k].lbound;
            if (rel < 0 || rel >= static_cast<i64>(arr->dims[k].count)) {
                detail = value_detail(Value::i4(subs[k]));
                break;
            }
        }
        raise(err::Subscript, detail);
    }
    return &arr->data[*off];
}

Value Engine::Impl::array_get(const Value& arr, Args& args) { return *array_slot(arr.arr, args); }

Value Engine::Impl::invoke_object(const ObjectRef& obj, i32 dispid, u16 flags, Args& args,
                                  std::u16string_view detail) {
    if (!obj) raise(err::ObjectRequired, std::u16string(detail));
    Value r;
    ExcepInfo ex;
    const HRESULT h = obj->invoke(dispid, flags, args, &r, ex);
    if (hr::failed(h)) {
        if (h == hr::DISP_E_MEMBERNOTFOUND || h == hr::DISP_E_UNKNOWNNAME)
            raise(err::NoSuchMember, std::u16string(detail));
        if (h == hr::DISP_E_BADPARAMCOUNT) raise(err::WrongArgs, std::u16string(detail));
        raise(com_error(h, &ex, h == hr::DISP_E_EXCEPTION ? std::u16string() : std::u16string(detail)));
    }
    return r;
}

Value Engine::Impl::invoke_name(const ObjectRef& obj, const std::u16string& name, u16 flags, Args& args,
                                std::u16string_view detail) {
    if (!obj) raise(err::ObjectRequired, std::u16string(detail));
    i32 dispid = 0;
    const HRESULT h = obj->get_dispid(name, dispid);
    if (hr::failed(h)) raise(err::NoSuchMember, std::u16string(detail));
    return invoke_object(obj, dispid, flags, args, detail);
}

Value Engine::Impl::call_member(const Expr& e, const Value& base, const std::u16string& name,
                                const std::vector<ExprPtr>* argx, Frame& f, u16 flags, std::u16string_view detail) {
    (void)e;
    if (!base.is_object() || !base.obj) {
        std::u16string bd;
        if (e.kind == ExprKind::Member && e.a) bd = describe(*e.a);
        else if (e.kind == ExprKind::Call && e.a && e.a->kind == ExprKind::Member && e.a->a) bd = describe(*e.a->a);
        raise(err::ObjectRequired, bd);
    }
    std::vector<Value> temps;
    Args a;
    std::vector<ArrayRef> locks;
    ArrayLock guard{locks};
    if (argx != nullptr) eval_args(*argx, f, temps, a, locks);
    // A class instance reached through Me sees its private members.
    if (auto* ci = base.obj->as_class_instance(); ci != nullptr && ci == f.me) {
        const std::u16string key = fold(name);
        if (Value* fld = ci->field(key)) {
            if (a.size() == 0) return *fld;
            if (fld->is_array()) return *array_slot(fld->arr, a);
            if (fld->is_object() && fld->obj) return invoke_object(fld->obj, DISPID_VALUE, flags, a, name);
            raise(err::TypeMismatch, name);
        }
        const Proc* p = ci->proc(key, ProcKind::PropertyGet);
        if (p == nullptr) p = ci->proc(key, ProcKind::Function);
        if (p == nullptr) p = ci->proc(key, ProcKind::Sub);
        if (p != nullptr) return call_proc(*p, ci, a);
    }
    i32 dispid = 0;
    if (hr::failed(base.obj->get_dispid(name, dispid))) raise(err::NoSuchMember, std::u16string(detail));
    if (a.size() > 0) {
        // obj.Prop(args) where Prop takes none: the arguments go to the
        // default member of Prop's value (m.SubMatches(0)).
        Value r;
        ExcepInfo ex;
        const HRESULT h = base.obj->invoke(dispid, flags, a, &r, ex);
        if (h != hr::DISP_E_BADPARAMCOUNT) {
            if (hr::failed(h)) {
                if (h == hr::DISP_E_MEMBERNOTFOUND || h == hr::DISP_E_UNKNOWNNAME)
                    raise(err::NoSuchMember, std::u16string(detail));
                raise(com_error(h, &ex, h == hr::DISP_E_EXCEPTION ? std::u16string() : std::u16string(detail)));
            }
            return r;
        }
        Args none;
        Value inner = invoke_object(base.obj, dispid, flags, none, detail);
        if (inner.is_array()) return array_get(inner, a);
        if (!inner.is_object() || !inner.obj) raise(err::WrongArgs, std::u16string(detail));
        return invoke_object(inner.obj, DISPID_VALUE, flags, a, detail);
    }
    return invoke_object(base.obj, dispid, flags, a, detail);
}

Value Engine::Impl::index_or_call(const Expr& e, Frame& f, bool statement) {
    const Expr& callee = *e.a;
    const u16 flags = statement ? DISPATCH_METHOD : static_cast<u16>(DISPATCH_METHOD | DISPATCH_PROPERTYGET);
    switch (callee.kind) {
    case ExprKind::Name:
        return call_name(e, callee.name, &e.args, f, statement, true);
    case ExprKind::Member: {
        Value base = eval(*callee.a, f);
        return call_member(callee, base, callee.name, &e.args, f, flags, describe(callee));
    }
    case ExprKind::WithMember: {
        if (f.with.empty()) raise(err::InvalidReference);
        Value base = f.with.back();
        return call_member(callee, base, callee.name, &e.args, f, flags, callee.name);
    }
    default: {
        Value v = eval(callee, f);
        std::vector<Value> temps;
        Args a;
        std::vector<ArrayRef> locks;
        ArrayLock guard{locks};
        eval_args(e.args, f, temps, a, locks);
        if (v.is_array()) return array_get(v, a);
        if (v.is_object()) return invoke_object(v.obj, DISPID_VALUE, flags, a, describe(callee));
        raise(err::TypeMismatch, describe(callee));
    }
    }
}

Value Engine::Impl::call_name(const Expr& e, const std::u16string& name, const std::vector<ExprPtr>* argx, Frame& f,
                              bool statement, bool has_parens) {
    (void)e;
    const std::u16string key = fold(name);
    const u16 flags = statement ? DISPATCH_METHOD : static_cast<u16>(DISPATCH_METHOD | DISPATCH_PROPERTYGET);
    const bool with_args = argx != nullptr && (has_parens || !argx->empty());
    auto args_of = [&](std::vector<Value>& temps, Args& a, std::vector<ArrayRef>& locks) {
        if (argx != nullptr) eval_args(*argx, f, temps, a, locks);
    };

    // A Function's own name inside it is its result; with arguments it is
    // a recursive call.
    const bool own_name = f.proc != nullptr && (f.proc->kind == ProcKind::Function || f.proc->kind == ProcKind::PropertyGet) &&
                          iequals(f.proc->name, name);
    if (!(own_name && with_args)) {
        if (Slot* slot = find_var(key, f)) {
            Value* v = slot->v;
            if (!with_args && !statement) {
                Value r = *v;
                r.literal = slot->is_const;
                return r;
            }
            std::vector<Value> temps;
            Args a;
            std::vector<ArrayRef> locks;
            ArrayLock guard{locks};
            args_of(temps, a, locks);
            if (v->is_array() && with_args) return array_get(*v, a);
            if (v->is_object()) {
                if (!v->obj) raise(err::ObjectRequired, name);
                ObjectRef obj = v->obj;
                return invoke_object(obj, DISPID_VALUE, flags, a, name);
            }
            raise(err::TypeMismatch, name);
        }
    }
    std::vector<Value> temps;
    Args a;
    std::vector<ArrayRef> locks;
    ArrayLock guard{locks};
    // Class members by bare name inside a method.
    if (f.me != nullptr && f.me->has_proc(key)) {
        const Proc* p = f.me->proc(key, ProcKind::PropertyGet);
        if (p == nullptr) p = f.me->proc(key, ProcKind::Function);
        if (p == nullptr) p = f.me->proc(key, ProcKind::Sub);
        if (p != nullptr) {
            args_of(temps, a, locks);
            return call_proc(*p, f.me, a);
        }
    }
    if (auto it = procs.find(key); it != procs.end()) {
        auto proc = it->second;
        args_of(temps, a, locks);
        return call_proc(*proc, nullptr, a);
    }
    if (key == u"err") {
        if (!with_args && !statement) return Value::object(err_object);
        args_of(temps, a, locks);
        return invoke_object(err_object, DISPID_VALUE, flags, a, name);
    }
    if (const Builtin* b = find_builtin(key)) {
        args_of(temps, a, locks);
        if (static_cast<int>(a.size()) < b->min_args || static_cast<int>(a.size()) > b->max_args)
            raise(err::WrongArgs, std::u16string(b->name));
        try {
            Value r = b->fn(*this, f, a);
            r.literal = false;
            return r;
        } catch (ScriptError& se) {
            if (se.detail.empty() && !se.compile && se.number != err::DivByZero && se.source == kRuntimeSource)
                se.detail = b->name;
            throw;
        }
    }
    if (NamedItem* item = find_item(key)) {
        ObjectRef obj = item->get();
        if (!with_args && !statement) return Value::object(obj);
        args_of(temps, a, locks);
        if (!obj) raise(err::ObjectRequired, name);
        return invoke_object(obj, DISPID_VALUE, flags, a, name);
    }
    {
        ObjectRef gobj;
        i32 gid = 0;
        if (global_member(name, gobj, gid)) {
            args_of(temps, a, locks);
            return invoke_object(gobj, gid, flags, a, name);
        }
    }
    if (auto c = find_constant(key)) {
        if (with_args) raise(err::TypeMismatch, name);
        Value r = *c;
        r.literal = true;
        return r;
    }
    if (f.option_explicit) raise(err::VariableUndefined, name);
    Slot* slot = declare_implicit(key, name, f);
    if (!with_args && !statement) return *slot->v;
    raise(err::TypeMismatch, name);
}

Value Engine::Impl::call_proc(const Proc& p, ClassInstance* me, Args& args) {
    if (depth >= kMaxDepth) raise(err::OutOfStack);
    if (args.size() != p.params.size()) raise(err::WrongArgs, p.name);
    struct Depth {
        int& d;
        explicit Depth(int& x) : d(x) { ++d; }
        ~Depth() { --d; }
    } depth_guard(depth);
    Frame nf;
    nf.proc = &p;
    nf.me = me;
    nf.option_explicit = p.option_explicit;
    for (usize i = 0; i < p.params.size(); ++i) {
        const std::u16string key = fold(p.params[i].name);
        if (p.params[i].by_val || !args.byref[i]) {
            nf.own(key, copy_value(*args.values[i]));
        } else {
            nf.vars[key] = Slot{args.values[i], false};
        }
    }
    if (p.kind == ProcKind::Function || p.kind == ProcKind::PropertyGet) nf.vars[fold(p.name)] = Slot{&nf.result, false};
    hoist(p.body, nf);
    (void)exec_block(p.body, nf);
    return strip(std::move(nf.result));
}

// ---- names ----------------------------------------------------------------------

Slot* Engine::Impl::find_var(const std::u16string& folded, Frame& f) {
    if (auto it = f.vars.find(folded); it != f.vars.end()) return &it->second;
    if (f.me != nullptr) {
        // Fields are reached through a per-frame alias slot.
        if (Value* fld = f.me->field(folded)) {
            f.vars[folded] = Slot{fld, false};
            return &f.vars[folded];
        }
    }
    if (&f != &globals) {
        if (auto it = globals.vars.find(folded); it != globals.vars.end()) return &it->second;
    }
    return nullptr;
}

Slot* Engine::Impl::declare_implicit(const std::u16string& folded, const std::u16string& name, Frame& f) {
    (void)name;
    // Code run by Execute declares its implicit variables globally
    // (measured: dynamic.vbs).
    Frame& target = f.dynamic > 0 ? globals : f;
    target.own(folded);
    return &target.vars[folded];
}

NamedItem* Engine::Impl::find_item(const std::u16string& folded) {
    for (auto& it : items)
        if (fold(it->name) == folded) return it.get();
    return nullptr;
}

bool Engine::Impl::global_member(const std::u16string& name, ObjectRef& obj, i32& dispid) {
    for (auto& it : items) {
        if ((it->flags & SCRIPTITEM_GLOBALMEMBERS) == 0) continue;
        ObjectRef o = it->get();
        if (!o) continue;
        i32 id = 0;
        if (!hr::failed(o->get_dispid(name, id))) {
            obj = o;
            dispid = id;
            return true;
        }
    }
    return false;
}

ObjectRef Engine::Impl::new_instance(const std::u16string& class_name) {
    const std::u16string key = fold(class_name);
    if (auto it = classes.find(key); it != classes.end()) {
        auto inst = std::make_shared<ClassInstance>(*this, it->second);
        inst->initialize();
        return inst;
    }
    if (key == u"regexp") return make_regexp();
    raise(err::ClassNotDefined, class_name);
}

// ---- Execute / Eval / GetRef ------------------------------------------------------

void Engine::Impl::execute_in(std::u16string_view code, Frame& f) {
    std::shared_ptr<Program> prog;
    try {
        prog = parse_program(code, 1, 0);
    } catch (ScriptError& e) {
        // A compilation error reaches the caller as a runtime error with
        // the compilation source (measured: dynamic.vbs).
        ScriptError r = e;
        r.compile = false;
        r.line = 0;
        r.column = 0;
        throw r;
    }
    register_program(prog);
    hoist(prog->body, f);
    const bool saved_resume = f.resume_next;
    struct Dyn {
        Frame& f;
        explicit Dyn(Frame& x) : f(x) { ++f.dynamic; }
        ~Dyn() { --f.dynamic; }
    } dyn(f);
    const Flow flow = exec_block(prog->body, f);
    f.resume_next = saved_resume;
    (void)flow;
}

Value Engine::Impl::eval_in(std::u16string_view code, Frame& f) {
    ExprPtr expr;
    std::shared_ptr<Program> prog;
    try {
        prog = parse_expression(code, 1, 0, expr);
    } catch (ScriptError& e) {
        ScriptError r = e;
        r.compile = false;
        r.line = 0;
        r.column = 0;
        throw r;
    }
    programs.push_back(prog);
    return eval(*expr, f);
}

ObjectRef Engine::Impl::get_ref(const std::u16string& name) {
    auto it = procs.find(fold(name));
    if (it == procs.end()) raise(err::InvalidCall);
    return make_proc_ref(*this, it->second);
}

// ---- Rnd ------------------------------------------------------------------------

float Engine::Impl::rnd(std::optional<float> x) {
    // The VB generator (measured exactly, rnd.vbs): a 24-bit LCG; a negative
    // argument reseeds from its Single bits first, zero repeats the last.
    if (x.has_value() && *x == 0) return rnd_last;
    if (x.has_value() && *x < 0) {
        u32 bits;
        const float v = *x;
        std::memcpy(&bits, &v, sizeof bits);
        rnd_seed = (bits + (bits >> 24)) & 0xFFFFFFu;
    }
    rnd_seed = (rnd_seed * 0x43FD43FDu + 0xC39EC3u) & 0xFFFFFFu;
    rnd_last = static_cast<float>(rnd_seed) / 16777216.0f;
    return rnd_last;
}

void Engine::Impl::randomize(std::optional<double> seed) {
    const double s = seed.has_value() ? *seed : static_cast<double>(timer_seconds());
    u64 bits;
    std::memcpy(&bits, &s, sizeof bits);
    const u32 hi = static_cast<u32>(bits >> 32);
    const u32 mix = ((hi & 0xFFFFu) ^ (hi >> 16)) << 8;
    rnd_seed = (rnd_seed & 0xFF0000FFu) | mix;
}

bool Engine::Impl::truthy(const Value& v) {
    if (v.is_null() || v.is_empty()) return false;
    return to_bool(v, locale);
}

// ---- ClassInstance ------------------------------------------------------------

ClassInstance::ClassInstance(Engine::Impl& eng, std::shared_ptr<ClassDef> def) : eng_(eng), def_(std::move(def)) {
    fields_.resize(def_->vars.size());
    i32 next_id = 1;
    for (usize i = 0; i < def_->vars.size(); ++i) {
        const ClassVar& cv = def_->vars[i];
        const std::u16string key = fold(cv.item.name);
        field_index_[key] = i;
        if (cv.item.is_array) {
            if (cv.item.bounds.empty()) {
                fields_[i] = Value::array(std::make_shared<SafeArray>());
            } else {
                std::vector<SafeArray::Bound> dims;
                for (const ExprPtr& b : cv.item.bounds) dims.push_back({0, static_cast<u32>(b->value.i + 1)});
                auto a = SafeArray::make(dims);
                a->fixed = true;
                fields_[i] = Value::array(a);
            }
        }
        if (cv.is_public && dispids_.count(key) == 0) {
            dispids_[key] = next_id++;
            dispid_names_.push_back(key);
        }
    }
    for (const auto& p : def_->procs) {
        const std::u16string key = fold(p->name);
        if (p->is_public && dispids_.count(key) == 0) {
            dispids_[key] = next_id++;
            dispid_names_.push_back(key);
        }
    }
}

ClassInstance::~ClassInstance() {
    if (terminated_) return;
    terminated_ = true;
    const Proc* term = proc(u"class_terminate", ProcKind::Sub);
    if (term == nullptr) return;
    try {
        Args none;
        (void)eng_.call_proc(*term, this, none);
    } catch (...) {
        // An error in Class_Terminate is not reported to the destroyer.
    }
}

void ClassInstance::initialize() {
    if (const Proc* init = proc(u"class_initialize", ProcKind::Sub)) {
        Args none;
        (void)eng_.call_proc(*init, this, none);
    }
}

Value* ClassInstance::field(std::u16string_view folded, bool* is_public) {
    auto it = field_index_.find(std::u16string(folded));
    if (it == field_index_.end()) return nullptr;
    if (is_public != nullptr) *is_public = def_->vars[it->second].is_public;
    return &fields_[it->second];
}

const Proc* ClassInstance::proc(std::u16string_view folded, ProcKind kind) const {
    for (const auto& p : def_->procs)
        if (p->kind == kind && fold(p->name) == folded) return p.get();
    return nullptr;
}

bool ClassInstance::has_proc(std::u16string_view folded) const {
    for (const auto& p : def_->procs)
        if (fold(p->name) == folded) return true;
    return false;
}

HRESULT ClassInstance::get_dispid(std::u16string_view name, i32& dispid) {
    auto it = dispids_.find(fold(name));
    if (it == dispids_.end()) return hr::DISP_E_UNKNOWNNAME;
    dispid = it->second;
    return hr::S_OK;
}

HRESULT ClassInstance::invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) {
    (void)excep;
    std::u16string key;
    const Proc* def_proc = nullptr;
    if (dispid == DISPID_VALUE) {
        if (!def_->default_member) return hr::DISP_E_MEMBERNOTFOUND;
        key = fold(def_->default_member->name);
        def_proc = def_->default_member.get();
    } else if (dispid >= 1 && static_cast<usize>(dispid) <= dispid_names_.size()) {
        key = dispid_names_[static_cast<usize>(dispid) - 1];
    } else {
        return hr::DISP_E_MEMBERNOTFOUND;
    }
    // Public fields.
    bool pub = false;
    if (Value* fld = field(key, &pub); fld != nullptr && pub && def_proc == nullptr) {
        if ((flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) != 0) {
            if (args.size() == 0) return hr::DISP_E_BADPARAMCOUNT;
            Value v = *args.values.back();
            v.literal = false;
            if ((flags & DISPATCH_PROPERTYPUTREF) != 0 && !v.is_object()) return hr::control(err::ObjectRequired);
            if (args.size() == 1) {
                *fld = v.arr ? Value::array(v.arr->clone()) : std::move(v);
                return hr::S_OK;
            }
            if (!fld->is_array()) return hr::DISP_E_TYPEMISMATCH;
            Args idx;
            for (usize k = 0; k + 1 < args.size(); ++k) {
                idx.values.push_back(args.values[k]);
                idx.byref.push_back(false);
            }
            *eng_.array_slot(fld->arr, idx) = std::move(v);
            return hr::S_OK;
        }
        if (args.size() == 0) {
            if (result) *result = *fld;
            return hr::S_OK;
        }
        if (fld->is_array()) {
            if (result) *result = *eng_.array_slot(fld->arr, args);
            return hr::S_OK;
        }
        if (fld->is_object() && fld->obj) return fld->obj->invoke(DISPID_VALUE, flags, args, result, excep);
        return hr::DISP_E_TYPEMISMATCH;
    }
    const Proc* p = nullptr;
    if ((flags & DISPATCH_PROPERTYPUTREF) != 0) {
        p = proc(key, ProcKind::PropertySet);
        if (p == nullptr) p = proc(key, ProcKind::PropertyLet);
    } else if ((flags & DISPATCH_PROPERTYPUT) != 0) {
        p = proc(key, ProcKind::PropertyLet);
    } else {
        if (def_proc != nullptr) p = def_proc;
        if (p == nullptr && (flags & DISPATCH_PROPERTYGET) != 0) p = proc(key, ProcKind::PropertyGet);
        if (p == nullptr) p = proc(key, ProcKind::Function);
        if (p == nullptr) p = proc(key, ProcKind::Sub);
        if (p == nullptr) p = proc(key, ProcKind::PropertyGet);
    }
    if (p == nullptr || !p->is_public) return hr::DISP_E_MEMBERNOTFOUND;
    if (args.size() != p->params.size()) return hr::DISP_E_BADPARAMCOUNT;
    Value r = eng_.call_proc(*p, this, args);
    if (result) *result = std::move(r);
    return hr::S_OK;
}

}  // namespace vitreo::winapi::vbscript
