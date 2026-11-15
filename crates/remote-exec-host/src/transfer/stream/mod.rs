//! Streaming transfer over the yamux protocol.
//!
//! The source prepares roots and streams entries; the destination owns root
//! placement, collision checks, and replace cleanup.

mod context;
mod destination_path;
mod export;
mod import;

pub use context::TransferContext;
pub use export::{
    ExportEvent, ExportStream, PreparedExport, PreparedExportRoot, prepare_export, stream_export,
};
pub use import::{ImportWriter, prepare_import};
