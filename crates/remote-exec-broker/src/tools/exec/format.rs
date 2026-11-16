use remote_exec_proto::public::CommandToolResult;
use remote_exec_proto::rpc::ExecWarning;

pub(super) fn prepend_warning_text(text: String, warnings: &[ExecWarning]) -> String {
    if warnings.is_empty() {
        return text;
    }

    let warning_text = if warnings.len() == 1 {
        format!("Warning: {}", warnings[0].message)
    } else {
        format!(
            "Warnings:\n{}",
            warnings
                .iter()
                .map(|warning| format!("- {}", warning.message))
                .collect::<Vec<_>>()
                .join("\n")
        )
    };

    format!("{warning_text}\n\n{text}")
}

pub(super) fn format_exec_text(result: &CommandToolResult) -> String {
    let command = result
        .session_command
        .as_deref()
        .map(|cmd| format!("Command: {cmd}\n"))
        .unwrap_or_default();
    let original = result
        .original_token_count
        .map(|count| format!("\nOriginal token count: {count}"))
        .unwrap_or_default();
    let status = match result.status.as_str() {
        "lost" => result.error.as_ref().map_or_else(
            || "Process lost: the daemon no longer has this session".to_string(),
            |error| format!("Process lost: {}", error.render_text()),
        ),
        "exited" => result.exit_code.map_or_else(
            || "Process exited".to_string(),
            |code| format!("Process exited with code {code}"),
        ),
        _ => result.session_id.as_deref().map_or_else(
            || "Process running".to_string(),
            |id| format!("Process running with session ID {id}"),
        ),
    };
    format!(
        "{command}Chunk ID: {}\nWall time: {:.3} seconds\n{status}{original}\nOutput:\n{}",
        result.chunk_id.as_deref().unwrap_or("n/a"),
        result.wall_time_seconds,
        result.output
    )
}

#[cfg(test)]
mod tests {
    use super::{format_exec_text, prepend_warning_text};
    use remote_exec_proto::public::CommandToolResult;
    use remote_exec_proto::rpc::ExecWarning;

    #[test]
    fn format_command_text_includes_original_token_count_when_present() {
        let text = format_exec_text(&completed_response());

        assert!(text.contains("Original token count: 6"));
    }

    #[test]
    fn format_poll_text_includes_original_token_count_when_present() {
        let text = format_exec_text(&completed_response());

        assert!(text.contains("Original token count: 6"));
    }

    #[test]
    fn format_poll_text_includes_command_when_present() {
        let text = format_exec_text(&completed_response());

        assert!(text.starts_with("Command: printf hi\n"));
    }

    #[test]
    fn prepend_warning_text_prefixes_single_warning() {
        let text = prepend_warning_text(
            "Process exited with code 0".to_string(),
            &[ExecWarning::apply_patch_via_exec_command()],
        );

        assert_eq!(
            text,
            format!(
                "Warning: {}\n\nProcess exited with code 0",
                ExecWarning::apply_patch_via_exec_command().message
            )
        );
    }

    #[test]
    fn terminal_status_does_not_infer_liveness_from_a_missing_exit_code() {
        let mut result = completed_response();
        result.exit_code = None;
        assert!(format_exec_text(&result).contains("Process exited\n"));
        result.status = "lost".to_string();
        assert!(format_exec_text(&result).contains("Process lost:"));
    }

    fn completed_response() -> CommandToolResult {
        CommandToolResult {
            target: "builder-a".to_string(),
            chunk_id: Some("abc123".to_string()),
            wall_time_seconds: 0.25,
            exit_code: Some(0),
            session_id: None,
            session_command: Some("printf hi".to_string()),
            original_token_count: Some(6),
            output: "one two three".to_string(),
            status: "exited".to_string(),
            error: None,
            output_path: None,
            next_offset: 13,
            total_bytes: 13,
            gap: false,
            earliest_offset: 0,
            warnings: Vec::new(),
        }
    }
}
