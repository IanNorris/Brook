# Run a Brook Rust tool from the workspace with build-time environment
# isolation. Build is the default action for brook_rust_staticlib().
#
# Required for every ACTION: CARGO, RUSTC, WORKSPACE and TARGET_DIRECTORY.
# build: CRATE, TRIPLE, PROFILE, ARCHIVE, optional ENVIRONMENT entries joined by "|",
#        optional FEATURES (comma-separated crate features, empty for none).
# test: no additional arguments.
# cbindgen: CBINDGEN and GENERATED_HEADER.

if(NOT DEFINED ACTION)
    set(ACTION build)
endif()
set(required_arguments CARGO RUSTC WORKSPACE TARGET_DIRECTORY)
if(ACTION STREQUAL "build")
    list(APPEND required_arguments CRATE TRIPLE PROFILE ARCHIVE)
elseif(ACTION STREQUAL "cbindgen")
    list(APPEND required_arguments CBINDGEN GENERATED_HEADER)
elseif(NOT ACTION STREQUAL "test")
    message(FATAL_ERROR "BrookRustCargo.cmake: unknown ACTION '${ACTION}'")
endif()
foreach(required IN LISTS required_arguments)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "BrookRustCargo.cmake: -D${required}= is required")
    endif()
endforeach()

# Rust flags can replace the checked-in target settings. Build/profile
# overrides can change the target, and runners can replace the CTest process.
# Keep per-target linker settings: the dev shell supplies the host linker.
set(ScrubbedVariablePattern
    "^(RUSTC|RUSTDOC|RUSTFLAGS$|RUSTUP_TOOLCHAIN$|CARGO_ENCODED_RUST(DOC)?FLAGS$|CARGO_BUILD_|CARGO_TARGET_.*_(RUSTFLAGS|RUSTDOCFLAGS|RUNNER)$|CARGO_TARGET_DIR$|CARGO_PROFILE_|CARGO_INCREMENTAL$|CARGO_HOME$|CARGO_UNSTABLE_|__CARGO)")

execute_process(COMMAND "${CMAKE_COMMAND}" -E environment
    OUTPUT_VARIABLE environment_listing
    RESULT_VARIABLE listing_result)
if(NOT listing_result EQUAL 0)
    message(FATAL_ERROR "BrookRustCargo.cmake: cannot list the environment")
endif()
# Take only the names: turning whole NAME=VALUE lines into a CMake list lets an
# unmatched "[" in some value (ESC[1m in LESS_TERMCAP_md) swallow the lines
# after it, RUSTFLAGS included (Astra N246).
string(REGEX MATCHALL "(^|\n)[A-Za-z_][A-Za-z0-9_]*=" environment_lines "${environment_listing}")
set(scrubbed_names "")
foreach(line IN LISTS environment_lines)
    string(STRIP "${line}" line)
    string(FIND "${line}" "=" separator)
    if(separator LESS 1)
        continue()
    endif()
    string(SUBSTRING "${line}" 0 ${separator} name)
    if(name MATCHES "${ScrubbedVariablePattern}")
        unset(ENV{${name}})
        list(APPEND scrubbed_names "${name}")
    endif()
endforeach()
if(scrubbed_names)
    list(JOIN scrubbed_names " " scrubbed_text)
    message(STATUS "Rust: ignoring inherited ${scrubbed_text}")
endif()

# cbindgen starts Cargo itself. Use the same toolchain for its subprocess
# and for rustdoc when cargo test runs documentation tests.
get_filename_component(toolchain_bin "${CARGO}" DIRECTORY)
set(ENV{CARGO} "${CARGO}")
set(ENV{RUSTC} "${RUSTC}")
set(ENV{RUSTDOC} "${toolchain_bin}/rustdoc")
set(ENV{CARGO_TARGET_DIR} "${TARGET_DIRECTORY}")
# Keep configuration from the inherited Cargo home out of these actions.
set(ENV{CARGO_HOME} "${TARGET_DIRECTORY}/cargo-home")
set(ENV{CARGO_NET_OFFLINE} "true")
if(DEFINED ENVIRONMENT AND NOT ENVIRONMENT STREQUAL "")
    string(REPLACE "|" ";" chosen_entries "${ENVIRONMENT}")
    foreach(entry IN LISTS chosen_entries)
        string(FIND "${entry}" "=" separator)
        if(separator LESS 1)
            message(FATAL_ERROR "BrookRustCargo.cmake: bad ENVIRONMENT entry '${entry}'")
        endif()
        string(SUBSTRING "${entry}" 0 ${separator} name)
        math(EXPR value_start "${separator} + 1")
        string(SUBSTRING "${entry}" ${value_start} -1 value)
        set(ENV{${name}} "${value}")
    endforeach()
endif()

if(ACTION STREQUAL "build")
    set(command "${CARGO}" build --offline --locked
        --package "${CRATE}" --target "${TRIPLE}" --profile "${PROFILE}")
    if(DEFINED FEATURES AND NOT FEATURES STREQUAL "")
        list(APPEND command --features "${FEATURES}")
    endif()
elseif(ACTION STREQUAL "test")
    set(command "${CARGO}" test --offline --locked --workspace)
else()
    set(command "${CBINDGEN}" --config kernel/cbindgen.toml
        --crate brook_kernel --lockfile Cargo.lock --quiet --output "${GENERATED_HEADER}")
endif()

execute_process(COMMAND ${command}
    WORKING_DIRECTORY "${WORKSPACE}"
    RESULT_VARIABLE tool_result)
if(NOT tool_result STREQUAL "0")
    message(FATAL_ERROR "Rust: ${ACTION} failed (exit ${tool_result})")
endif()
if(ACTION STREQUAL "build")
    # Cargo leaves a fresh archive untouched. Touch it so the build tool does
    # not rerun the step for an input that did not change the output.
    file(TOUCH "${ARCHIVE}")
endif()
