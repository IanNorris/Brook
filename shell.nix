# Brook OS development shell for NixOS / nix-shell
# Usage: nix-shell (from repo root)
#
# Two compilers are available:
#   CC / CXX   — unwrapped Clang for kernel cross-compilation (freestanding targets).
#   HOST_CC / HOST_CXX — wrapped Clang+libc++ for host-native builds (unit tests).
#
# mkShellNoCC is used to prevent Nix from injecting system include paths that
# break libc++'s #include_next header chain.

{ pkgs ? import ./nix/nixpkgs.nix {} }:

let
  llvm = pkgs.llvmPackages_18;

  # A properly wrapped Clang+libc++ toolchain for host-target builds.
  hostCC = llvm.libcxxStdenv.cc;

  # Musl cross-compiler for building static userspace binaries (DOOM, etc.).
  muslCC = pkgs.pkgsCross.musl64.stdenv.cc;

  # Pinned Rust 1.94.1 with the kernel, loader and host targets (nix/rust-toolchain.nix).
  rustToolchain = import ./nix/rust-toolchain.nix { inherit pkgs; };
  # Only the toolchain's own binaries go on PATH. The overlay's derivation
  # propagates gcc-wrapper and binutils (its default host linker), which
  # would otherwise shadow cc, c++, ld, ar and friends for the C++ build.
  # Host Rust links with hostCC instead (CARGO_TARGET_..._LINKER below).
  rustToolchainBin = pkgs.runCommandLocal "brook-rust-toolchain-bin" { } ''
    mkdir -p $out/bin
    for tool in ${rustToolchain}/bin/*; do ln -s "$tool" $out/bin/; done
  '';
in
pkgs.mkShellNoCC {
  name = "brook-dev";

  packages = [
    # Kernel cross-compilation: unwrapped so cross-targets
    # (x86_64-unknown-windows, x86_64-elf) aren't polluted by Nix cc-wrapper flags.
    llvm.clang-unwrapped
    llvm.lld          # provides lld-link and ld.lld

    # Host-target compiler (wrapped Clang+libc++) for unit tests and tools.
    hostCC

    # Musl cross-compiler for static userspace binaries.
    muslCC

    pkgs.cmake
    pkgs.ninja

    # Rust port: pinned toolchain, header generator and coverage driver.
    rustToolchainBin
    pkgs.rust-cbindgen
    pkgs.cargo-llvm-cov

    # Runtime / testing
    pkgs.qemu
    pkgs.OVMF
    pkgs.vde2            # vde_switch + slirpvde for VM<->VM networking

    # Dev tools
    llvm.clang-tools      # clangd, clang-tidy, clang-format

    # Font baking (build-time TTF → kernel glyph atlas)
    pkgs.hack-font
    pkgs.dejavu_fonts
    (pkgs.python3.withPackages (ps: [ ps.freetype-py ps.pillow ps.cairosvg ps.capstone ps.pyelftools ps.pynacl ]))

    # Storage image creation (build-time FAT32 ramdisk image for VFS tests)
    pkgs.mtools
    pkgs.dosfstools
    pkgs.util-linux      # sfdisk for portable GPT/VMware probe images
    pkgs.e2fsprogs        # debugfs for ext2 disk images
    pkgs.lz4             # pinned host codec for immutable image tools
    pkgs.e2fsprogs.fuse2fs # fuse2fs for mounting ext2 images without sudo
    pkgs.fuse             # fusermount for fuse2fs
    pkgs.cacert           # standard root trust bundle in the guest initrd
    (pkgs.lib.getBin pkgs.openssl) # sign and verify closure stage plans
  ];

  shellHook = ''
    # Kernel cross-compilation compiler (unwrapped, no Linux-specific flags)
    export CC="${llvm.clang-unwrapped}/bin/clang"
    export CXX="${llvm.clang-unwrapped}/bin/clang++"
    # Unwrapped Clang's own resource dir lacks its builtin headers (stdarg.h,
    # stddef.h, ...); they live in the separate lib output.
    export BROOK_CLANG_RESOURCE_DIR="${llvm.clang-unwrapped.lib}/lib/clang/${pkgs.lib.versions.major llvm.clang-unwrapped.version}"

    # Host-target compiler (wrapped Clang+libc++ for native builds)
    export HOST_CC="${hostCC}/bin/cc"
    export HOST_CXX="${hostCC}/bin/c++"

    # Musl cross-compiler for static userspace binaries (DOOM, etc.)
    export MUSL_CC="${muslCC}/bin/x86_64-unknown-linux-musl-gcc"

    # Library paths for host linking
    export LIBRARY_PATH="${llvm.libcxx}/lib:${pkgs.glibc}/lib"
    export LD_LIBRARY_PATH="${llvm.libcxx}/lib"

    export OVMF_CODE="${pkgs.OVMF.fd}/FV/OVMF_CODE.fd"
    export OVMF_VARS="${pkgs.OVMF.fd}/FV/OVMF_VARS.fd"
    export BROOK_DESKTOP_FONT_TTF="${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans.ttf"
    export HACK_FONT_TTF="${pkgs.hack-font}/share/fonts/truetype/Hack-Regular.ttf"
    export BROOK_ZONEINFO="${pkgs.tzdata}/share/zoneinfo"
    export BROOK_CA_BUNDLE="${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt"
    # Python ctypes does not discover Nix store libraries through ldconfig.
    export BROOK_IMAGE_LZ4_LIBRARY="${pkgs.lib.getLib pkgs.lz4}/lib/liblz4.so.1"
    export BROOK_EXT2_LIBRARY="${pkgs.lib.getLib pkgs.e2fsprogs}/lib/libext2fs.so.2"

    # Rust port (PLAN.md 1.2): CMake uses these exact binaries, never a
    # rustup rustc from /run/current-system/sw/bin; Cargo never fetches.
    export BROOK_CARGO="${rustToolchain}/bin/cargo"
    export BROOK_RUSTC="${rustToolchain}/bin/rustc"
    export CARGO_NET_OFFLINE=true
    # Host-target Rust (cargo test, brook_rust_host) links with the same
    # wrapped Clang+libc++ as the C++ host tests.
    export CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER="${hostCC}/bin/cc"

    echo "Brook dev shell ready (Clang $(clang --version | head -1))"
  '';
}
