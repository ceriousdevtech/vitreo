#pragma once
/// @file vbs_parser.hpp
/// @brief VBScript lexer and parser (VBScript Language Reference: lexical
/// conventions, statements, operator precedence). Compilation errors are
/// thrown as ScriptError with the measured number and token position
/// (tools/oracle_probe/vbscript/scripts/err_compile_*.vbs).

#include "winapi/script/vbscript/vbs_ast.hpp"
#include "winapi/script/vbscript/vbs_error.hpp"

#include <memory>
#include <string_view>

namespace vitreo::winapi::vbscript {

/// Parse a script block. @p first_line numbers its first line (the
/// IActiveScriptParse ulStartingLineNumber, 0-based there, 1-based here).
[[nodiscard]] std::shared_ptr<Program> parse_program(std::u16string_view source, u32 first_line, u64 context);
/// Parse one expression (Eval, SCRIPTTEXT_ISEXPRESSION).
[[nodiscard]] std::shared_ptr<Program> parse_expression(std::u16string_view source, u32 first_line, u64 context,
                                                        ExprPtr& out);

}  // namespace vitreo::winapi::vbscript
