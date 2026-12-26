#pragma once
/// @file vbs_ast.hpp
/// @brief The parsed form of VBScript source (VBScript Language Reference
/// "Statements", "Operators", "Operator Precedence").

#include "winapi/script/vbscript/vbs_value.hpp"

#include <memory>
#include <string>
#include <vector>

namespace vitreo::winapi::vbscript {

struct Stmt;
struct Expr;
using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;
using Block = std::vector<StmtPtr>;

enum class Op : u8 {
    // binary
    Imp, Eqv, Xor, Or, And, Eq, Ne, Lt, Gt, Le, Ge, Is, Concat, Add, Sub, Mod, IntDiv, Mul, Div, Pow,
    // unary
    Not, Neg, Plus,
};

enum class ExprKind : u8 {
    Literal,   ///< value
    Name,      ///< name (a bare identifier, maybe with args when `call`)
    Member,    ///< base.name
    WithMember,///< .name inside With
    Call,      ///< callee(args): array index, call or default member
    Unary,
    Binary,
    Paren,     ///< (a): forces ByVal
    New,       ///< New ClassName
    Me,
    Nothing,
};

struct Expr {
    ExprKind kind{ExprKind::Literal};
    u32 line{0}, column{0};
    Value value;               ///< Literal
    std::u16string name;       ///< Name / Member / WithMember / New
    Op op{Op::Add};
    ExprPtr a;                 ///< Member base, Call callee, operand / left
    ExprPtr b;                 ///< right operand
    std::vector<ExprPtr> args; ///< Call arguments (nullptr = omitted)
};

enum class StmtKind : u8 {
    Assign, Set, CallStmt, Dim, ReDim, Const, If, Select, For, ForEach, Do, While, Exit, With,
    OnErrorResume, OnErrorGoto0, Erase, Randomize, Nop,
};

enum class ExitKind : u8 { Do, For, Function, Sub, Property };

struct DimItem {
    std::u16string name;
    u32 line{0}, column{0};
    bool is_array{false};          ///< "Dim a()" or "Dim a(n)"
    std::vector<ExprPtr> bounds;   ///< upper bounds; empty for a dynamic array
};

struct CaseClause {
    std::vector<ExprPtr> values;   ///< empty: Case Else
    Block body;
};

struct Stmt {
    StmtKind kind{StmtKind::Nop};
    u32 line{0}, column{0};
    ExprPtr target;                ///< Assign/Set/For/ForEach target, CallStmt callee, With object
    ExprPtr value;                 ///< Assign/Set value, Select/Do/While condition, Randomize seed
    ExprPtr to, step;              ///< For
    bool call_keyword{false};      ///< `Call x(...)`
    std::vector<ExprPtr> args;     ///< CallStmt arguments without parentheses
    std::vector<DimItem> dims;     ///< Dim / ReDim / Erase names
    bool preserve{false};
    std::vector<std::pair<std::u16string, ExprPtr>> consts;
    std::vector<ExprPtr> conds;    ///< If / ElseIf conditions
    std::vector<Block> blocks;     ///< If branches (+ else last when has_else), loop bodies
    bool has_else{false};
    std::vector<CaseClause> cases;
    bool until{false};             ///< Do Until / Loop Until
    bool test_after{false};        ///< Loop While/Until
    ExitKind exit{ExitKind::Do};
    bool is_private{false};        ///< Private/Public at script level (Dim forms)
};

enum class ProcKind : u8 { Sub, Function, PropertyGet, PropertyLet, PropertySet };

struct Param {
    std::u16string name;
    bool by_val{false};
    bool is_array{false};
};

struct Proc {
    std::u16string name;
    ProcKind kind{ProcKind::Sub};
    std::vector<Param> params;
    Block body;
    bool is_public{true};
    bool is_default{false};
    u32 line{0}, column{0};
    u64 context{0};                ///< script block cookie
    bool option_explicit{false};   ///< its script block has Option Explicit
};

struct ClassVar {
    DimItem item;
    bool is_public{true};
};

struct ClassDef {
    std::u16string name;
    std::vector<ClassVar> vars;
    std::vector<std::shared_ptr<Proc>> procs;
    std::shared_ptr<Proc> default_member;
};

/// One parsed script block (a ParseScriptText call, an Execute string).
struct Program {
    Block body;
    std::vector<std::shared_ptr<Proc>> procs;
    std::vector<std::shared_ptr<ClassDef>> classes;
    bool option_explicit{false};
    std::vector<std::u16string> lines;  ///< source lines (error reports)
    u32 first_line{1};
    u64 context{0};
};

}  // namespace vitreo::winapi::vbscript
