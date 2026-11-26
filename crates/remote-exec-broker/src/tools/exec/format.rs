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

pub(super) fn format_exec_text(
    result: &CommandToolResult,
    include_running_output_path: bool,
) -> String {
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
    let output_path = if include_running_output_path && result.status == "running" {
        result
            .output_path
            .as_ref()
            .map_or_else(String::new, |path| format!("\nOutput file: {path}"))
    } else {
        String::new()
    };
    format!(
        "Chunk ID: {}\nWall time: {:.3} seconds\n{status}{output_path}{original}\nOutput:\n{}",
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
    fn format_exec_text_starts_at_chunk_metadata_and_includes_token_count() {
        let text = format_exec_text(&completed_response(), false);

        assert!(text.starts_with("Chunk ID: abc123\n"));
        assert!(text.contains("Original token count: 6"));
    }

    #[test]
    fn format_exec_text_preserves_program_output_verbatim() {
        let mut result = completed_response();
        result.output = "Command: printed by the program\nnext line\n".into();
        assert!(format_exec_text(&result, false).ends_with(&format!("Output:\n{}", result.output)));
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
        assert!(format_exec_text(&result, true).contains("Process exited\n"));
        result.status = "lost".to_string();
        assert!(format_exec_text(&result, true).contains("Process lost:"));
    }

    #[test]
    fn initial_running_response_includes_available_output_path() {
        let mut result = completed_response();
        result.status = "running".to_string();
        result.session_id = Some("sess_example".to_string());
        result.output_path = Some("/tmp/exec-output.log".to_string());

        let text = format_exec_text(&result, true);

        assert!(text.contains("Process running with session ID sess_example\n"));
        assert!(text.contains("Output file: /tmp/exec-output.log\n"));
    }

    #[test]
    fn output_path_is_omitted_for_stdin_and_terminal_responses() {
        let mut result = completed_response();
        result.status = "running".to_string();
        result.output_path = Some("/tmp/exec-output.log".to_string());
        assert!(!format_exec_text(&result, false).contains("Output file:"));

        result.status = "exited".to_string();
        assert!(!format_exec_text(&result, true).contains("Output file:"));
    }

    #[test]
    fn initial_running_response_omits_missing_output_path() {
        let mut result = completed_response();
        result.status = "running".to_string();

        assert!(!format_exec_text(&result, true).contains("Output file:"));
    }

    fn completed_response() -> CommandToolResult {
        CommandToolResult {
            target: "builder-a".to_string(),
            chunk_id: Some("abc123".to_string()),
            wall_time_seconds: 0.25,
            exit_code: Some(0),
            session_id: None,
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
