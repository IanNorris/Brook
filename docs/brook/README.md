# Brook concepts

Brook-specific design and process pages. General operating-system background lives in [../os-concepts/](../os-concepts/README.md). Code links here instead of repeating long explanations in comments.

## Page template

Each page uses these sections, in this order:

1. **Purpose**: what the page is for and who reads it.
2. **Concept**: the idea, in prose, with the reason behind it.
3. **Where in the code**: files, directories and commands.
4. **Links**: related pages and the tasks that own the page's content.

## Pages

| Page | Covers |
|---|---|
| [rust-port.md](rust-port.md) | The incremental C++ to Rust port: facades, the three steps, the twin rule, feature switches |
| [strong-types.md](strong-types.md) | Unit types (`VirtualAddress`, `PageCount`, `Nanoseconds`, ...) and why bare integers are banned |
| [unsafe-policy.md](unsafe-policy.md) | Where `unsafe` may live, the FFI boundary, the review registry |
| [code-map.md](code-map.md) | The symbol database: finding existing code before writing new code |
| [categories.md](categories.md) | The category taxonomy, module layout and naming rules |
| [RustGoldens.md](RustGoldens.md) | Golden files that pin C++ behaviour for the port |
| [rust-gate.md](rust-gate.md) | The gate every port change passes, and the serialized merge queue |
