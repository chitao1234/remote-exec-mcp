use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ApplyPatchInput {
    pub target: String,
    /// Patch text. Earlier successful operations remain applied after a later
    /// operation fails, including when that endpoint rejects an oversized file.
    pub input: String,
    #[serde(default)]
    pub workdir: Option<String>,
    /// Explicit encoding for files read or written by this patch. The target daemon validates support.
    #[serde(default)]
    pub encoding: Option<String>,
}

#[derive(Debug, Clone, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ViewImageInput {
    pub target: String,
    /// Image path. The endpoint returns PNG/JPEG/WebP bytes unchanged and
    /// rejects images that exceed its image-specific size or dimension limits.
    pub path: String,
    #[serde(default)]
    pub workdir: Option<String>,
    #[serde(default)]
    pub detail: Option<String>,
}
