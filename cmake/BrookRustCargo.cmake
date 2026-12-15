# Build-time driver for brook_rust_staticlib(): runs the pinned cargo in a
# scrubbed environment (cmake -P, so the scrub happens when the build runs,
# not when it was configured).
#
# Cargo and rustc read many variables that would silently change what the
# kernel gets: RUSTC/RUSTC_WRAPPER swap the compiler, RUSTFLAGS and
# CARGO_ENCODED_RUSTFLAGS replace (not extend) the target rustflags in
# rust/.cargo/config.toml (code-model=kernel and the rest), CARGO_BUILD_* and
# CARGO_PROFILE_* override the workspace, and CARGO_HOME brings a user config.
# Every such variable is removed by name pattern; then only what this build chose is
# set. Inputs (all -D):
#   CARGO       pinned cargo           RUSTC        pinned rustc (version-checked at configure)
#   WORKSPACE   rust/ directory        TARGET_DIRECTORY  CARGO_TARGET_DIR
#   CRATE TRIPLE PROFILE               ENVIRONMENT  NAME=VALUE entries joined by "|"
#   ARCHIVE     the archive to touch after a successful build

foreach(required CARGO RUSTC WORKSPACE TARGET_DIRECTORY CRATE TRIPLE PROFILE ARCHIVE)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "BrookRustCargo.cmake: -D${required}= is required")
    endif()
endforeach()

# Prefixes (and exact names) of variables Cargo or rustc act on. Per-target
# linker and runner variables stay: a staticlib is never linked by Cargo, and
# host builds need the dev shell's linker.
set(ScrubbedVariablePattern
    "^(RUSTC|RUSTFLAGS$|RUSTDOCFLAGS$|RUSTUP_TOOLCHAIN$|CARGO_ENCODED_RUSTFLAGS$|CARGO_BUILD_|CARGO_TARGET_.*_RUSTFLAGS$|CARGO_TARGET_DIR$|CARGO_PROFILE_|CARGO_INCREMENTAL$|CARGO_HOME$|CARGO_UNSTABLE_|__CARGO)")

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

set(ENV{RUSTC} "${RUSTC}")
set(ENV{CARGO_TARGET_DIR} "${TARGET_DIRECTORY}")
# A private CARGO_HOME keeps ~/.cargo/config.toml out of the kernel build.
set(ENV{CARGO_HOME} "${TARGET_DIRECTORY}/cargo-home")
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

execute_process(
    COMMAND "${CARGO}" build --offline --locked
        --package "${CRATE}" --target "${TRIPLE}" --profile "${PROFILE}"
    WORKING_DIRECTORY "${WORKSPACE}"
    RESULT_VARIABLE cargo_result)
if(NOT cargo_result EQUAL 0)
    message(FATAL_ERROR "Rust: cargo build ${CRATE} failed (exit ${cargo_result})")
endif()
# Cargo leaves a fresh archive untouched; touch it so the build tool does not
# rerun the step for an input that did not change the output.
file(TOUCH "${ARCHIVE}")
