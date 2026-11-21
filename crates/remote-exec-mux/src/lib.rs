//! Shared yamux transport helpers for the broker and daemons.

pub mod duplex;
pub mod error;
pub mod exec;
pub mod file;
pub mod finite_input;
pub mod frame;
pub mod handshake;
pub mod image;
pub mod liveness;
pub mod mux;
pub mod rpc;

pub use error::{MuxError, RpcError, domain_to_wire, wire_to_domain};
pub use frame::{
    FrameError, FramePiece, FrameRead, FrameWrite, Framed, FramedRead, FramedWrite, flush_frame,
    read_frame, read_frame_piece, write_encoded, write_frame, write_message, write_owned_frame,
};
pub use handshake::{activate, read_hello, read_welcome, write_hello, write_welcome};
pub use liveness::{LivenessConfig, supervise_liveness};
pub use mux::{
    BoxedIo, BoxedIoStream, MuxHandle, MuxState, MuxStream, StreamAbortGuard, StreamAbortHandle,
    start_client, start_server,
};
pub use rpc::{
    RpcOperation, read_request, read_response, read_response_tlv, write_error, write_request,
    write_response,
};
