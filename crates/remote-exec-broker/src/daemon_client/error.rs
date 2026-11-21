use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::RpcErrorCode;

#[derive(Debug)]
pub enum DaemonClientError {
    Transport(anyhow::Error),
    RequestTimeout(anyhow::Error),
    ConnectionRejected(anyhow::Error),
    Rpc { error: Error },
    Decode(anyhow::Error),
}

impl DaemonClientError {
    pub fn rpc_code(&self) -> Option<&str> {
        match self {
            Self::Rpc { error } => Some(error.code.as_str()),
            _ => None,
        }
    }

    pub fn rpc_error_code(&self) -> Option<RpcErrorCode> {
        self.rpc_code().and_then(RpcErrorCode::from_wire_value)
    }

    pub fn is_rpc_error_code(&self, expected: RpcErrorCode) -> bool {
        self.rpc_error_code() == Some(expected)
    }

    pub fn is_connection_rejected(&self) -> bool {
        matches!(self, Self::ConnectionRejected(_))
    }

    /// Convert into `anyhow`, preserving the structured error when present.
    pub fn into_anyhow(self) -> anyhow::Error {
        match self {
            Self::Rpc { error } => anyhow::Error::new(error),
            Self::RequestTimeout(error) => anyhow::Error::new(Error::new(
                RpcErrorCode::RequestTimeout,
                format!("{error:#}"),
            )),
            Self::Transport(error) => error.context("daemon transport error"),
            Self::ConnectionRejected(error) => error.context("daemon connection rejected"),
            Self::Decode(error) => {
                if error
                    .to_string()
                    .starts_with("daemon returned malformed exec response: ")
                {
                    error
                } else {
                    error.context("daemon decode error")
                }
            }
        }
    }
}

impl std::fmt::Display for DaemonClientError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Transport(err) => write!(f, "daemon transport error: {err:#}"),
            Self::RequestTimeout(err) => write!(f, "daemon request timeout: {err:#}"),
            Self::ConnectionRejected(err) => write!(f, "daemon connection rejected: {err:#}"),
            Self::Decode(err) => {
                let message = format!("{err:#}");
                if message.starts_with("daemon returned malformed exec response: ") {
                    f.write_str(&message)
                } else {
                    write!(f, "daemon decode error: {message}")
                }
            }
            Self::Rpc { error } => write!(f, "{error}"),
        }
    }
}

impl std::error::Error for DaemonClientError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Rpc { error } => Some(error),
            Self::Transport(err)
            | Self::RequestTimeout(err)
            | Self::ConnectionRejected(err)
            | Self::Decode(err) => Some(err.as_ref()),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cause_projection_keeps_native_leaf_and_timeout_classification() {
        let cause = || {
            anyhow::Error::new(std::io::Error::from_raw_os_error(13)).context("reading daemon body")
        };
        let decode = DaemonClientError::Decode(cause()).to_string();
        assert!(decode.contains("reading daemon body"));
        assert!(decode.contains("13"));
        let timeout = DaemonClientError::RequestTimeout(cause()).into_anyhow();
        let domain = timeout.downcast_ref::<Error>().unwrap();
        assert_eq!(
            domain.code.as_str(),
            RpcErrorCode::RequestTimeout.wire_value()
        );
        assert!(domain.message.contains("reading daemon body"));
        assert!(domain.message.contains("13"));
        let transported = DaemonClientError::Transport(cause()).into_anyhow();
        let chain = format!("{transported:#}");
        assert_eq!(chain.matches("reading daemon body").count(), 1);
        assert!(chain.contains("13"));
    }
}
