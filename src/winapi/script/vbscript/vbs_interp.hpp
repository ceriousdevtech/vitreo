#pragma once
/// @file vbs_interp.hpp
/// @brief Engine internals shared by the interpreter, the operators, the
/// built-in functions and the built-in objects.

#include "winapi/script/vbscript/vbs_ast.hpp"
#include "winapi/script/vbscript/vbs_engine.hpp"

#include <deque>
#include <functional>
#include <map>
#include <unordered_map>

namespace vitreo::winapi::vbscript {

/// A variable: its storage and whether it may be assigned.
struct Slot {
    Value* v{nullptr};
    bool is_const{false};
};

class ClassInstance;
struct Frame;

/// One built-in function (VBScript Language Reference "Functions").
struct Builtin {
    const char16_t* name;
    int min_args;
    int max_args;
    Value (*fn)(Engine::Impl& eng, Frame& frame, Args& args);
};
/// Lookup by folded name; nullptr when not a built-in.
[[nodiscard]] const Builtin* find_builtin(std::u16string_view folded);
/// A built-in constant (vbCrLf, vbObjectError, ...).
[[nodiscard]] std::optional<Value> find_constant(std::u16string_view folded);

/// A procedure call's or a script level's variables.
struct Frame {
    const Proc* proc{nullptr};          ///< null at script level
    ClassInstance* me{nullptr};         ///< class methods
    std::unordered_map<std::u16string, Slot> vars;  ///< folded name
    std::deque<Value> storage;          ///< owned variables
    Value result;                       ///< Function / Property Get result
    std::vector<Value> with;            ///< With objects, innermost last
    bool resume_next{false};
    bool option_explicit{false};
    bool global{false};                 ///< the script-level frame
    int dynamic{0};                     ///< inside Execute: implicit variables are global

    Value* own(const std::u16string& folded, Value v = {}) {
        storage.push_back(std::move(v));
        Value* p = &storage.back();
        vars[folded] = Slot{p, false};
        return p;
    }
};

/// A Class instance (IDispatch over its public members).
class ClassInstance final : public Object {
public:
    ClassInstance(Engine::Impl& eng, std::shared_ptr<ClassDef> def);
    ~ClassInstance() override;

    HRESULT get_dispid(std::u16string_view name, i32& dispid) override;
    HRESULT invoke(i32 dispid, u16 flags, Args& args, Value* result, ExcepInfo& excep) override;
    [[nodiscard]] std::u16string type_name() override { return def_->name; }
    ClassInstance* as_class_instance() override { return this; }

    [[nodiscard]] const ClassDef& def() const { return *def_; }
    /// A field by folded name (private included); null when none.
    [[nodiscard]] Value* field(std::u16string_view folded, bool* is_public = nullptr);
    /// Procedures of a name (Get/Let/Set share one).
    [[nodiscard]] const Proc* proc(std::u16string_view folded, ProcKind kind) const;
    [[nodiscard]] bool has_proc(std::u16string_view folded) const;
    void initialize();
    /// The interpreter calls this before the last reference goes away
    /// (Class_Terminate needs a live Me).
    void set_terminated() { terminated_ = true; }

private:
    Engine::Impl& eng_;
    std::shared_ptr<ClassDef> def_;
    std::vector<Value> fields_;
    std::unordered_map<std::u16string, usize> field_index_;
    std::unordered_map<std::u16string, i32> dispids_;   ///< public members
    std::vector<std::u16string> dispid_names_;
    bool terminated_{false};
};

/// The Err object.
struct ErrState {
    i32 number{0};
    std::u16string description;
    std::u16string source;
    std::u16string help_file;
    i32 help_context{0};
    void clear() { *this = ErrState{}; }
    void set(const ScriptError& e) {
        number = e.number;
        description = e.description;
        source = e.source;
        help_file = e.help_file;
        help_context = static_cast<i32>(e.help_context);
    }
};

enum class Flow : u8 { Normal, ExitDo, ExitFor, ExitProc };

struct NamedItem {
    std::u16string name;
    u32 flags{0};
    std::function<ObjectRef()> resolve;
    ObjectRef obj;
    bool resolved{false};
    ObjectRef get() {
        if (!resolved) {
            resolved = true;
            if (resolve) obj = resolve();
        }
        return obj;
    }
};

struct Engine::Impl {
    explicit Impl(EngineHost& h);

    EngineHost& host;
    LocaleInfo locale;
    u32 lcid{0x409};
    Frame globals;
    std::unordered_map<std::u16string, std::shared_ptr<Proc>> procs;       ///< folded
    std::unordered_map<std::u16string, std::shared_ptr<ClassDef>> classes; ///< folded
    std::vector<std::shared_ptr<NamedItem>> items;
    std::vector<std::shared_ptr<Program>> programs;   ///< every parsed block (keeps the AST alive)
    std::vector<std::shared_ptr<Program>> pending;
    ErrState err;
    ObjectRef err_object;
    ObjectRef global_obj;
    u32 rnd_seed{0x50000};
    float rnd_last{0};
    bool interrupted{false};
    int depth{0};
    const Program* current_program{nullptr};

    // -- programs --
    void register_program(const std::shared_ptr<Program>& prog);
    std::optional<ScriptError> run_program(const Program& prog, Frame& frame);

    // -- statements --
    Flow exec_block(const Block& block, Frame& f);
    Flow exec(const Stmt& s, Frame& f);
    Flow exec_inner(const Stmt& s, Frame& f);
    void hoist(const Block& block, Frame& f);
    void dim(const DimItem& d, Frame& f, bool hoisting);
    void redim(const Stmt& s, Frame& f);
    void assign(const Expr& target, const Expr& value_expr, Frame& f, bool set);
    void assign_value(const Expr& target, Value v, Frame& f, bool set);
    Flow for_loop(const Stmt& s, Frame& f);
    Flow for_each(const Stmt& s, Frame& f);
    Flow call_statement(const Stmt& s, Frame& f);

    // -- expressions --
    Value eval(const Expr& e, Frame& f);
    /// eval, then an object's default value (operators, Let, conversions).
    Value eval_value(const Expr& e, Frame& f);
    Value default_value(const Value& v, std::u16string_view detail);
    /// Storage an expression names (a variable or an array element), for
    /// ByRef passing; null when it is not one. @p locked receives an array
    /// whose element was returned (its lock count was raised).
    Value* lvalue(const Expr& e, Frame& f, ArrayRef& locked);
    Value call_name(const Expr& e, const std::u16string& name, const std::vector<ExprPtr>* args, Frame& f,
                    bool statement, bool has_parens);
    Value call_member(const Expr& e, const Value& base, const std::u16string& name,
                      const std::vector<ExprPtr>* args, Frame& f, u16 flags, std::u16string_view detail);
    Value index_or_call(const Expr& e, Frame& f, bool statement);
    void eval_args(const std::vector<ExprPtr>& exprs, Frame& f, std::vector<Value>& temps, Args& args,
                   std::vector<ArrayRef>& locks);
    Value invoke_object(const ObjectRef& obj, i32 dispid, u16 flags, Args& args, std::u16string_view detail);
    Value invoke_name(const ObjectRef& obj, const std::u16string& name, u16 flags, Args& args,
                      std::u16string_view detail);
    Value call_proc(const Proc& p, ClassInstance* me, Args& args);
    Value array_get(const Value& arr, Args& args);
    Value* array_slot(const ArrayRef& arr, Args& args);
    std::u16string describe(const Expr& e) const;

    // -- name lookup --
    Slot* find_var(const std::u16string& folded, Frame& f);
    Slot* declare_implicit(const std::u16string& folded, const std::u16string& name, Frame& f);
    NamedItem* find_item(const std::u16string& folded);
    /// A named item with SCRIPTITEM_GLOBALMEMBERS that has the member.
    bool global_member(const std::u16string& name, ObjectRef& obj, i32& dispid);
    ObjectRef new_instance(const std::u16string& class_name);

    // -- operators (vbs_ops.cpp) --
    Value binary(Op op, const Value& a, const Value& b);
    Value unary(Op op, const Value& a);
    Value compare(Op op, const Value& a, const Value& b);
    /// Case-sensitive (binary) or text comparison of strings: -1/0/1.
    int compare_strings(const std::u16string& a, const std::u16string& b, bool text) const;
    bool truthy(const Value& v);

    // -- Execute / Eval / GetRef --
    void execute_in(std::u16string_view code, Frame& f);
    Value eval_in(std::u16string_view code, Frame& f);
    ObjectRef get_ref(const std::u16string& name);

    // -- Rnd / Randomize --
    float rnd(std::optional<float> x);
    void randomize(std::optional<double> seed);
};

/// ObjectRef helpers (vbs_objects.cpp).
[[nodiscard]] ObjectRef make_err_object(Engine::Impl& eng);
[[nodiscard]] ObjectRef make_global_object(Engine::Impl& eng);
[[nodiscard]] ObjectRef make_proc_ref(Engine::Impl& eng, std::shared_ptr<Proc> proc);

/// Raise from a host object's Invoke: fill EXCEPINFO with a VBScript error.
HRESULT excep_from(const ScriptError& e, ExcepInfo& ex);

}  // namespace vitreo::winapi::vbscript
