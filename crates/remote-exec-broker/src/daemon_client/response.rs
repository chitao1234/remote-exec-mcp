use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::{RpcErrorBody, RpcErrorCode};

use super::DaemonClientError;

#[derive(Clone, Copy)]
pub(in crate::daemon_client) enum RpcErrorDecodePolicy {
    Strict,
    Lenient,
}

pub(in crate::daemon_client) async fn decode_rpc_error(
    response: reqwest::Response,
    decode_policy: RpcErrorDecodePolicy,
) -> DaemonClientError {
    match response.text().await {
        Ok(body) => decode_rpc_error_body(body),
        Err(err) => match decode_policy {
            RpcErrorDecodePolicy::Strict => DaemonClientError::Transport(err.into()),
            RpcErrorDecodePolicy::Lenient => decode_rpc_error_body(err.to_string()),
        },
    }
}

pub(in crate::daemon_client) fn decode_rpc_error_body(body: String) -> DaemonClientError {
    match serde_json::from_str::<RpcErrorBody>(&body) {
        Ok(body) => {
            let wire = body.wire_code().to_string();
            let error = match RpcErrorCode::from_wire_value(&wire) {
                Some(code) => Error::new(code, body.message),
                None => Error::unknown(wire, body.message),
            };
            DaemonClientError::Rpc { error }
        }
        Err(_) => DaemonClientError::Rpc {
            error: Error::unknown("non_json_error", body),
        },
    }
}
