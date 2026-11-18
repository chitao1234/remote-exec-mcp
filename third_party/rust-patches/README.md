This directory contains local crates.io patch copies that keep the workspace building on Rust 1.85.0 and maintain the MCP transport behavior used by the broker.

Each patched crate started from the published crates.io source for the same version:

- `darling`, `darling_core`, and `darling_macro`: lowered declared `rust-version` to `1.85.0`
- `process-wrap`: lowered declared `rust-version` and replaced trait-object upcasting with stable downcasting helpers
- `rmcp`: rewrote a small number of `let`-chain expressions that require a newer compiler; joins cancelled outgoing sends and response sends before closing the transport, so a backpressured stdio writer cannot keep shutdown waiting on its mutex after the response-drain deadline. Regression coverage lives in `crates/remote-exec-broker/tests/rmcp_shutdown.rs`.

Canonical unified diffs live in `patches/`. Each patch is relative to the vendored crate root and should describe the full delta from the pristine crates.io source to the corresponding directory in this tree.

These patches are wired in through the root `Cargo.toml` `[patch.crates-io]` section.
