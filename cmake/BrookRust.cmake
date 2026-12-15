# Build a crate of the rust/ Cargo workspace as a static library and expose it
# as an IMPORTED STATIC target that C/C++ targets link like any other library.
#
#   brook_rust_staticlib(<target> CRATE <crate> TRIPLE <triple> PROFILE <profile>
#                        [WORKSPACE <directory>] [ENVIRONMENT NAME=VALUE ...]
#                        [FEATURES <feature> ...])
#
# FEATURES are crate features passed to cargo --features (test hooks only;
# default kernels build with none). WORKSPACE defaults to rust/. Test-only crates (for example the parity
# harness self-test twin) pass their own workspace so they never join the
# kernel workspace, its policy checks or its Cargo.lock.
#
# Cargo owns the Rust dependency graph; CMake only reruns it when a file in
# Cargo's dep-info (.d) or a workspace manifest changed, so a no-change build
# does nothing. The toolchain is the pinned nix-shell one (BROOK_CARGO, see
# shell.nix); a different rustc fails configure rather than producing objects
# the reviewed unsafe and link audits never saw.

include_guard(GLOBAL)

# The one Rust version the build accepts. Bump together with shell.nix.
set(BROOK_RUST_VERSION "1.94.1")

if(NOT DEFINED BROOK_ROOT)
    message(FATAL_ERROR "BrookRust.cmake needs BROOK_ROOT")
endif()
set(BROOK_RUST_WORKSPACE "${BROOK_ROOT}/rust")

# The dev shell's BROOK_CARGO wins over a cached value, so re-entering a newer
# shell picks up its toolchain without a fresh build directory.
if(DEFINED ENV{BROOK_CARGO} AND NOT "$ENV{BROOK_CARGO}" STREQUAL "")
    set(BROOK_CARGO "$ENV{BROOK_CARGO}" CACHE FILEPATH "Pinned cargo used for the Rust static libraries" FORCE)
endif()
if(NOT BROOK_CARGO)
    find_program(BROOK_CARGO cargo)
endif()
if(NOT BROOK_CARGO OR NOT EXISTS "${BROOK_CARGO}")
    message(FATAL_ERROR "Rust: cargo not found. Build inside nix-shell (shell.nix sets BROOK_CARGO).")
endif()
set(BROOK_CARGO "${BROOK_CARGO}" CACHE FILEPATH "Pinned cargo used for the Rust static libraries")

# rustc sits next to the pinned cargo; asking cargo would honour rustup
# overrides. Looked up (not cached) and version-checked on every configure, so
# it always belongs to the current BROOK_CARGO. The cargo driver passes it as
# RUSTC, so the checked compiler is the one that runs.
get_filename_component(_brook_cargo_directory "${BROOK_CARGO}" DIRECTORY)
unset(BROOK_RUSTC)
unset(BROOK_RUSTC CACHE)
find_program(BROOK_RUSTC rustc HINTS "${_brook_cargo_directory}" NO_DEFAULT_PATH NO_CACHE)
if(NOT BROOK_RUSTC)
    message(FATAL_ERROR "Rust: no rustc next to ${BROOK_CARGO}")
endif()
execute_process(COMMAND "${BROOK_RUSTC}" -V
    OUTPUT_VARIABLE _brook_rustc_version
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _brook_rustc_result)
if(NOT _brook_rustc_result EQUAL 0 OR NOT _brook_rustc_version MATCHES "^rustc ${BROOK_RUST_VERSION} ")
    message(FATAL_ERROR
        "Rust: ${BROOK_RUSTC} reports '${_brook_rustc_version}', need rustc ${BROOK_RUST_VERSION}. "
        "Build inside nix-shell.")
endif()
message(STATUS "Rust: ${_brook_rustc_version} (${BROOK_CARGO})")

set(BROOK_RUST_CARGO_DRIVER "${CMAKE_CURRENT_LIST_DIR}/BrookRustCargo.cmake")

# Shared by every Rust library of this build tree so crates compile once.
set(BROOK_RUST_TARGET_DIRECTORY "${CMAKE_BINARY_DIR}/rust")

# Inputs Cargo reads that its dep-info does not list.
set(BROOK_RUST_MANIFESTS
    "${BROOK_RUST_WORKSPACE}/Cargo.toml"
    "${BROOK_RUST_WORKSPACE}/Cargo.lock"
    "${BROOK_RUST_WORKSPACE}/.cargo/config.toml")
file(GLOB _brook_rust_crate_manifests "${BROOK_RUST_WORKSPACE}/*/Cargo.toml")
list(APPEND BROOK_RUST_MANIFESTS ${_brook_rust_crate_manifests})

function(brook_rust_staticlib target)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "CRATE;TRIPLE;PROFILE;WORKSPACE" "ENVIRONMENT;FEATURES")
    foreach(required CRATE TRIPLE PROFILE)
        if(NOT ARG_${required})
            message(FATAL_ERROR "brook_rust_staticlib(${target}): ${required} is required")
        endif()
    endforeach()

    if(ARG_WORKSPACE)
        set(workspace "${ARG_WORKSPACE}")
        set(manifests "${workspace}/Cargo.toml" "${workspace}/Cargo.lock")
        if(EXISTS "${workspace}/.cargo/config.toml")
            list(APPEND manifests "${workspace}/.cargo/config.toml")
        endif()
    else()
        set(workspace "${BROOK_RUST_WORKSPACE}")
        set(manifests ${BROOK_RUST_MANIFESTS})
    endif()

    set(output_directory "${BROOK_RUST_TARGET_DIRECTORY}/${ARG_TRIPLE}/${ARG_PROFILE}")
    set(archive "${output_directory}/lib${ARG_CRATE}.a")
    # Cargo writes this next to the archive; it lists every source rustc read.
    set(dep_info "${output_directory}/lib${ARG_CRATE}.d")
    # "|" joins the entries so the list survives as one -D argument.
    list(JOIN ARG_ENVIRONMENT "|" chosen_environment)
    # Cargo features of the crate, comma-separated as cargo --features takes them.
    list(JOIN ARG_FEATURES "," chosen_features)

    add_custom_command(
        OUTPUT "${archive}"
        # The shared driver removes inherited compiler, flag and Cargo overrides
        # at build time, then runs the checked toolchain.
        COMMAND ${CMAKE_COMMAND}
                "-DCARGO=${BROOK_CARGO}"
                "-DRUSTC=${BROOK_RUSTC}"
                "-DWORKSPACE=${workspace}"
                "-DTARGET_DIRECTORY=${BROOK_RUST_TARGET_DIRECTORY}"
                "-DCRATE=${ARG_CRATE}"
                "-DTRIPLE=${ARG_TRIPLE}"
                "-DPROFILE=${ARG_PROFILE}"
                "-DENVIRONMENT=${chosen_environment}"
                "-DFEATURES=${chosen_features}"
                "-DARCHIVE=${archive}"
                -P "${BROOK_RUST_CARGO_DRIVER}"
        DEPFILE "${dep_info}"
        DEPENDS ${manifests} "${BROOK_RUST_CARGO_DRIVER}"
        WORKING_DIRECTORY "${workspace}"
        COMMENT "Rust: cargo build ${ARG_CRATE} (${ARG_TRIPLE}, ${ARG_PROFILE})"
        USES_TERMINAL
        VERBATIM)
    add_custom_target(${target}_cargo DEPENDS "${archive}")

    add_library(${target} STATIC IMPORTED GLOBAL)
    set_target_properties(${target} PROPERTIES IMPORTED_LOCATION "${archive}")
    add_dependencies(${target} ${target}_cargo)
    set_property(GLOBAL APPEND PROPERTY BROOK_RUST_ARCHIVES "${archive}")
endfunction()
