use remote_exec_proto::error::Error;

/// Project at the public/cloneable result boundary without losing either the
/// domain fields or the operation context surrounding that domain error.
pub(crate) fn domain_error(error: &anyhow::Error) -> Option<Error> {
    let mut contexts = Vec::<String>::new();
    for cause in error.chain() {
        if let Some(error) = cause.downcast_ref::<Error>() {
            let mut error = error.clone();
            for context in contexts.iter().rev() {
                let prefix = format!("{context}: ");
                if error.message != *context && !error.message.starts_with(&prefix) {
                    error.message = prefix + &error.message;
                }
            }
            return Some(error);
        }
        // This wrapper already displays its full inner chain. Its source owns
        // the domain fields; including both would repeat the cause verbatim.
        if cause
            .downcast_ref::<crate::daemon_client::DaemonClientError>()
            .is_none()
        {
            contexts.push(cause.to_string());
        }
    }
    None
}
