use base64::Engine;
use remote_exec_proto::public::{ViewImageInput, ViewImageResult};
use remote_exec_proto::rpc::ImageReadRequest;
use rmcp::model::ContentBlock;

use crate::mcp_server::ToolCallOutput;

pub async fn view_image(
    state: &crate::BrokerState,
    input: ViewImageInput,
) -> anyhow::Result<ToolCallOutput> {
    crate::tools::validate_path(&input.path, "path")?;
    if let Some(workdir) = &input.workdir {
        crate::tools::validate_path(workdir, "workdir")?;
    }
    crate::request_context::set_current_target(input.target.as_str());
    let path = input.path.clone();
    tracing::info!(
        tool = "view_image",
        target = %input.target,
        path = %path,
        detail = input.detail.as_deref().unwrap_or("default"),
        has_workdir = input.workdir.is_some(),
        "image read requested"
    );
    let response = state
        .image_read(
            &input.target,
            &ImageReadRequest {
                path: input.path,
                workdir: input.workdir,
                detail: input.detail,
            },
        )
        .await?;
    let base64 = base64::engine::general_purpose::STANDARD.encode(&response.bytes.0);
    let image_content = ContentBlock::image(base64.clone(), response.mime_type.clone());
    let image_url = format!("data:{};base64,{base64}", response.mime_type);

    tracing::info!(
        tool = "view_image",
        target = %input.target,
        path = %path,
        detail = response.detail.as_deref().unwrap_or("default"),
        "image read completed"
    );

    Ok(ToolCallOutput::content_and_structured(
        vec![image_content],
        serde_json::to_value(ViewImageResult {
            target: input.target,
            image_url,
            detail: response.detail,
        })?,
    ))
}
