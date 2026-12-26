# ------------------------------------------------------------------------------
# Vitreo architecture checks
# ------------------------------------------------------------------------------
#
# Turn the guardrails from things a person remembers to run into things the
# build can run.
#
# These are targets rather than steps in the release workflow on purpose.
# .github/workflows/release.yml builds a DMG and does not run them. Targets
# work from any CI, from a git hook, or by hand:
#
#     cmake --build build --target architecture-check   # fast, no apps
#     cmake --build build --target smoke-check          # runs applications
#     cmake --build build --target vitreo-check         # both
#
# None is wired into all. A failing ratchet should block a merge, not stop a
# developer from building.

include_guard(GLOBAL)

find_package(Python3 COMPONENTS Interpreter QUIET)

if(NOT Python3_Interpreter_FOUND)
    message(STATUS "Vitreo: python3 not found — architecture-check targets unavailable")
    return()
endif()

set(_vitreo_tools ${CMAKE_SOURCE_DIR}/tools)

# Not every checkout carries every script or baseline under tools/. Each target
# below is declared only when the files its command names exist, so
# configuration succeeds either way, and the aggregates at the end depend on
# exactly the targets that were declared.
set(_vitreo_architecture_checks)
set(_vitreo_other_checks)

# --- Static checks: no build artifacts required, so these run anywhere -------

if(EXISTS "${_vitreo_tools}/architecture/check_forbidden_includes.py")
    add_custom_target(check-layering
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_forbidden_includes.py
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking layering (forbidden includes)"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-layering)
endif()

if(EXISTS "${_vitreo_tools}/architecture/report_file_sizes.py"
   AND EXISTS "${_vitreo_tools}/architecture/file_sizes_baseline.json")
    add_custom_target(check-file-sizes
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/report_file_sizes.py
                --baseline ${_vitreo_tools}/architecture/file_sizes_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking file-size ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-file-sizes)
endif()

# Not a ratchet -- a report. Included because a new cycle passes every other
# gate: the layering check only catches what someone thought to forbid, and
# this derives the graph instead.
if(EXISTS "${_vitreo_tools}/architecture/report_dependencies.py")
    add_custom_target(report-cycles
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/report_dependencies.py cycles
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Reporting module include cycles"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks report-cycles)
endif()

# Fails when a function body over the length guideline appears or an existing
# one grows. Functions are keyed by file and qualified name, never by line.
if(EXISTS "${_vitreo_tools}/architecture/check_function_length.py"
   AND EXISTS "${_vitreo_tools}/architecture/function_length_baseline.json")
    add_custom_target(check-function-length
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_function_length.py
                --baseline ${_vitreo_tools}/architecture/function_length_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking function-length ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-function-length)
endif()

# Fails on an environment variable or /tmp marker file the baseline does not
# list, or on a listed one read from a file that did not read it before.
if(EXISTS "${_vitreo_tools}/architecture/check_env_access.py"
   AND EXISTS "${_vitreo_tools}/architecture/env_access_baseline.json")
    add_custom_target(check-env-access
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_env_access.py
                --baseline ${_vitreo_tools}/architecture/env_access_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking environment and marker-file access ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-env-access)
endif()

# Fails when a helper that has one shared home (align_up, fnv1a, iequals, ...)
# gains a local definition site, or an existing site gains definitions.
if(EXISTS "${_vitreo_tools}/architecture/check_local_helpers.py"
   AND EXISTS "${_vitreo_tools}/architecture/local_helpers_baseline.json")
    add_custom_target(check-local-helpers
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_local_helpers.py
                --baseline ${_vitreo_tools}/architecture/local_helpers_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking local-helper redefinition ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-local-helpers)
endif()

# Fails on a new file whose header comment or name still describes the split
# that produced it: a stale @file tag, "Closed cut from", a _part<N> name.
if(EXISTS "${_vitreo_tools}/architecture/check_file_headers.py"
   AND EXISTS "${_vitreo_tools}/architecture/file_headers_baseline.json")
    add_custom_target(check-file-headers
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_file_headers.py
                --baseline ${_vitreo_tools}/architecture/file_headers_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking file-header and file-name ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-file-headers)
endif()

# Fails when a directory has more files off the namespace rule than the
# baseline allows, or opens an off-rule namespace the baseline does not list
# for it. Moving a file onto the rule never fails.
if(EXISTS "${_vitreo_tools}/architecture/report_namespaces.py"
   AND EXISTS "${_vitreo_tools}/architecture/namespaces_baseline.json")
    add_custom_target(check-namespaces
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/report_namespaces.py
                --baseline ${_vitreo_tools}/architecture/namespaces_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking directory-namespace ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-namespaces)
endif()

# --- Checks that need something built ----------------------------------------

# Compares every registered export -- name, stdcall bytes, arity, ordinal --
# against the recorded baseline. The gate that makes WinAPI extraction safe.
# Requires VITREO_ENABLE_WIN_ORACLE=ON, which is what builds dump_thunks.
if(EXISTS "${_vitreo_tools}/architecture/check_export_inventory.sh")
    if(TARGET dump_thunks)
        add_custom_target(check-exports
            COMMAND ${CMAKE_COMMAND} -E env VITREO_BUILD_DIR=${CMAKE_BINARY_DIR}
                    bash ${_vitreo_tools}/architecture/check_export_inventory.sh --check-names
            DEPENDS dump_thunks
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            COMMENT "Checking guest export inventory"
            VERBATIM
            USES_TERMINAL)
    else()
        add_custom_target(check-exports
            COMMAND ${CMAKE_COMMAND} -E echo
                    "check-exports needs -DVITREO_ENABLE_WIN_ORACLE=ON (builds dump_thunks)"
            COMMENT "Export inventory check unavailable"
            VERBATIM)
    endif()
    list(APPEND _vitreo_other_checks check-exports)
endif()

# Runs real Windows applications. --no-gui keeps it to the console guests, which
# take under a second between them and open no windows; the full suite launches
# Solitaire and StarCraft and takes about half a minute.
if(EXISTS "${_vitreo_tools}/compat/run_smoke_suite.py")
    add_custom_target(smoke-check
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/compat/run_smoke_suite.py --no-gui
        DEPENDS vitreo
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Running application smoke suite (headless subset)"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_other_checks smoke-check)

    add_custom_target(smoke-check-all
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/compat/run_smoke_suite.py
        DEPENDS vitreo
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Running application smoke suite (all, opens windows)"
        VERBATIM
        USES_TERMINAL)
endif()

# --- Aggregates ---------------------------------------------------------------

# Ratchets, not reports: report-cycles above prints the graph, this fails the
# build when a cycle appears that is not in the baseline. The distinction is
# not academic -- the cycle count went 5 -> 8 while the report was green,
# because a report cannot fail.
if(EXISTS "${_vitreo_tools}/architecture/report_dependencies.py"
   AND EXISTS "${_vitreo_tools}/architecture/cycles_baseline.json")
    add_custom_target(check-cycles
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/report_dependencies.py
                cycles --baseline ${_vitreo_tools}/architecture/cycles_baseline.json
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking module include-cycle ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-cycles)
endif()

# Fails when a new target publishes ${CMAKE_SOURCE_DIR}/src, which is what
# makes every other layering rule advisory. Existing offenders are baselined
# debt.
if(EXISTS "${_vitreo_tools}/architecture/check_public_src_include.py")
    add_custom_target(check-public-includes
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_public_src_include.py
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking public include-path ratchet"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-public-includes)
endif()

# The declared CMake target graph must be a DAG. This is a different question
# from report-cycles above, which derives cycles from include paths keyed by
# directory: five of those live inside a single target and cannot break a link.
# A cycle between two TARGETS is invisible in the build, because CMake papers
# over it by repeating archives on the link line.
if(EXISTS "${_vitreo_tools}/architecture/check_target_graph.py")
    add_custom_target(check-target-graph
        COMMAND ${Python3_EXECUTABLE} ${_vitreo_tools}/architecture/check_target_graph.py
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking that the target graph is acyclic"
        VERBATIM
        USES_TERMINAL)
    list(APPEND _vitreo_architecture_checks check-target-graph)
endif()

add_custom_target(architecture-check)
if(_vitreo_architecture_checks)
    add_dependencies(architecture-check ${_vitreo_architecture_checks})
endif()

add_custom_target(vitreo-check)
add_dependencies(vitreo-check architecture-check ${_vitreo_other_checks})
