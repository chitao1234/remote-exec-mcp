use std::fmt;

const REQUEST_ID_PREFIX: &str = "req_";

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct RequestId(String);

impl RequestId {
    pub fn new() -> Self {
        Self(format!(
            "{REQUEST_ID_PREFIX}{}",
            uuid::Uuid::new_v4().simple()
        ))
    }

    pub fn as_str(&self) -> &str {
        &self.0
    }
}

impl Default for RequestId {
    fn default() -> Self {
        Self::new()
    }
}

impl fmt::Display for RequestId {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

#[cfg(test)]
mod tests {
    use super::{REQUEST_ID_PREFIX, RequestId};

    #[test]
    fn generated_request_ids_are_prefixed_and_log_safe() {
        let id = RequestId::new();

        assert!(id.as_str().starts_with(REQUEST_ID_PREFIX));
        assert_eq!(id.as_str().len(), REQUEST_ID_PREFIX.len() + 32);
        assert!(
            id.as_str()
                .bytes()
                .all(|byte| (0x21..=0x7e).contains(&byte))
        );
    }
}
