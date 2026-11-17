pub use crate::generated::contract::RpcErrorCode;

#[cfg(test)]
mod tests {
    use super::RpcErrorCode;

    #[test]
    fn rpc_error_code_internal_wire_value_round_trips() {
        assert_eq!(RpcErrorCode::Internal.wire_value(), "internal_error");
        assert_eq!(
            RpcErrorCode::from_wire_value("internal_error"),
            Some(RpcErrorCode::Internal)
        );
    }

    #[test]
    fn rpc_error_code_exec_session_lock_timeout_round_trips() {
        assert_eq!(
            RpcErrorCode::ExecSessionLockTimeout.wire_value(),
            "exec_session_lock_timeout"
        );
        assert_eq!(
            RpcErrorCode::from_wire_value("exec_session_lock_timeout"),
            Some(RpcErrorCode::ExecSessionLockTimeout)
        );
    }

    #[test]
    fn rpc_error_code_stdin_write_timeout_round_trips() {
        assert_eq!(
            RpcErrorCode::StdinWriteTimeout.wire_value(),
            "stdin_write_timeout"
        );
        assert_eq!(
            RpcErrorCode::from_wire_value("stdin_write_timeout"),
            Some(RpcErrorCode::StdinWriteTimeout)
        );
    }

    #[test]
    fn legacy_internal_alias_is_rejected() {
        assert_eq!(RpcErrorCode::from_wire_value("internal"), None);
    }

    #[test]
    fn rpc_error_code_unknown_wire_value_returns_none() {
        assert_eq!(RpcErrorCode::from_wire_value("future_error_code"), None);
    }
}
