//! Typed reply and error assertions shared by daemon protocol tests.
#[allow(
    unused_imports,
    reason = "Shared across daemon integration test crates"
)]
pub use remote_exec_test_support::wire::{read_reply, remote_error};
