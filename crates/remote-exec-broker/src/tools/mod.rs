pub(crate) mod exec;
pub(crate) mod file;
pub(crate) mod image;
pub(crate) mod patch;
pub(crate) mod port_forward;
pub(crate) mod registry;
pub(crate) mod targets;
pub(crate) mod transfer;

pub(crate) fn validate_path(path: &str, field: &str) -> anyhow::Result<()> {
    anyhow::ensure!(!path.is_empty(), "{field} must not be empty");
    anyhow::ensure!(!path.contains('\0'), "{field} must not contain NUL");
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn path_shape_rejects_empty_and_nul_inputs() {
        assert!(super::validate_path("", "path").is_err());
        assert!(super::validate_path("a\0b", "path").is_err());
        assert!(super::validate_path("a/b", "path").is_ok());
    }
}
