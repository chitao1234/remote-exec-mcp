pub mod admin;
mod broker_tls;
pub mod cli;
mod client;
mod config;
mod daemon_client;
mod daemon_link;
mod error_context;
mod exec_stream;
mod exec_streaming;
mod exec_transcripts;
mod identity;
mod image_data;
mod local;
mod logging;
mod mcp_server;
mod port_forward;
mod request_context;
mod reverse_transport;
mod session_store;
mod startup;
mod state;
mod stdio;
mod target;
mod tools;
mod transcript_sink;

pub use client::{Connection, RemoteExecClient, ToolResponse, stream_exec};
pub use config::{BrokerConfig, ValidatedBrokerConfig};
pub use exec_streaming::StreamExec;
pub use logging::init_logging;
pub use startup::{build_state, run, run_until};
pub use state::BrokerState;
pub use target::TargetHandle;

pub fn install_crypto_provider() -> anyhow::Result<()> {
    broker_tls::install_crypto_provider()
}
