# Brook Rust workspace

Crates: `shared` (brook_shared, no_std, no unsafe), `kernel` (brook_kernel, staticlib plus rlib) and `loader` (brook_loader, empty until the UEFI skeleton).

Build inside `nix-shell`, offline and locked:

    cd rust
    cargo build --offline --locked -p brook_kernel --target x86_64-unknown-none --profile kernel-release
    cargo test --workspace --offline --locked
    cargo fmt --check

Conventions: no external dependencies; TitleCase module files need `#[allow(non_snake_case)]` on their `mod` line; category directories are created by the first task that uses them (see the taxonomy task).
