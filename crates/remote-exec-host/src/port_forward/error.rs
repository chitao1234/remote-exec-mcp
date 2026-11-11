use crate::HostRpcError;
use remote_exec_proto::rpc::RpcErrorCode;

pub(super) fn request_error(code: RpcErrorCode, message: impl Into<String>) -> HostRpcError {
    crate::error::logged_bad_request(code, message)
}

pub(super) fn operational_error(code: RpcErrorCode, message: impl Into<String>) -> HostRpcError {
    let message = message.into();
    tracing::warn!(
        code = code.wire_value(),
        %message,
        "daemon port forward operation failed"
    );
    HostRpcError::new(code, message)
}

pub(super) fn bind_error(code: RpcErrorCode) -> impl FnOnce(std::io::Error) -> HostRpcError {
    move |err| operational_error(code, err.to_string())
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum SessionCloseMode {
    GracefulClose,
    RetryableDetach,
    TerminalFailure,
}

pub(super) fn is_recoverable_pressure_error(error: &HostRpcError) -> bool {
    error.code.as_str() == RpcErrorCode::PortTunnelLimitExceeded.wire_value()
}

#[cfg(test)]
mod tests {
    use remote_exec_proto::rpc::RpcErrorCode;

    use super::{operational_error, request_error};

    #[test]
    fn request_error_stays_bad_request() {
        let error = request_error(RpcErrorCode::InvalidPortTunnel, "bad tunnel");
        assert_eq!(error.status(), 400);
        assert_eq!(error.code.as_str(), "invalid_port_tunnel");
    }

    #[test]
    fn operational_error_uses_server_side_status() {
        let error = operational_error(RpcErrorCode::PortConnectFailed, "connect failed");
        assert_eq!(error.status(), 503);
        assert_eq!(error.code.as_str(), "port_connect_failed");
    }
}
