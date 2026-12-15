# Pinned Rust toolchain for the Brook C++ -> Rust port (PLAN.md section 1.2).
#
# Rust 1.94.1 exactly, from oxalica/rust-overlay, pinned by rev and sha256
# like nix/nixpkgs.nix. Why not nixpkgs' rustc: it ships only the host std,
# and the kernel and loader targets (no_std) would then need -Zbuild-std
# (nightly or RUSTC_BOOTSTRAP), which the port refuses. The overlay's
# prebuilt rust-std components for x86_64-unknown-none and
# x86_64-unknown-uefi avoid that on stable.
#
# To update: change `rev` and `sha256`, then check that
# manifests/stable/<version>.nix exists at that rev.
# Prefetch hash: nix-prefetch-url --unpack https://github.com/oxalica/rust-overlay/archive/<rev>.tar.gz

{ pkgs }:

let
  # The commit that added the 1.94.1 stable manifest (2026-03-26).
  rev = "75900435aa883f84b038316864b3f60956681523";
  src = builtins.fetchTarball {
    url = "https://github.com/oxalica/rust-overlay/archive/${rev}.tar.gz";
    sha256 = "1fvyvf358z055x5risgj39gkq6zvm2cax0l94cl421xfrzzr54kn";
  };
  rustPkgs = pkgs.extend (import src);
in
rustPkgs.rust-bin.stable."1.94.1".minimal.override {
  # rust-src for rust-analyzer and cargo metadata on no_std targets;
  # llvm-tools for cargo-llvm-cov (llvm-cov, llvm-profdata) and objdump audits.
  extensions = [ "rust-src" "clippy" "rustfmt" "llvm-tools" ];
  targets = [ "x86_64-unknown-none" "x86_64-unknown-uefi" "x86_64-unknown-linux-gnu" ];
}
