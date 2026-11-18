use std::process::Command;

fn apply_patch() -> Command {
    Command::new(env!("CARGO_BIN_EXE_apply_patch"))
}

#[test]
fn prints_builtin_help() {
    let output = apply_patch().arg("--help").output().unwrap();

    assert!(output.status.success());
    assert_eq!(String::from_utf8(output.stderr).unwrap(), "");
    assert!(
        String::from_utf8(output.stdout)
            .unwrap()
            .contains("Apply a Codex-style patch")
    );
}

#[test]
fn prints_help_from_file() {
    let tempdir = tempfile::tempdir().unwrap();
    let help_path = tempdir.path().join("help.txt");
    std::fs::write(&help_path, "Custom help text\n").unwrap();

    let output = apply_patch()
        .arg("--help")
        .arg("--help-file")
        .arg(help_path)
        .output()
        .unwrap();

    assert!(output.status.success());
    assert_eq!(String::from_utf8(output.stderr).unwrap(), "");
    assert_eq!(
        String::from_utf8(output.stdout).unwrap(),
        "Custom help text\n"
    );
}

#[test]
fn help_file_without_help_is_ignored() {
    let tempdir = tempfile::tempdir().unwrap();
    let missing_help_path = tempdir.path().join("missing-help.txt");
    let patch = "*** Begin Patch\n*** Add File: created.txt\n+hello\n*** End Patch\n";

    let output = apply_patch()
        .current_dir(tempdir.path())
        .arg("--help-file")
        .arg(missing_help_path)
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .spawn()
        .and_then(|mut child| {
            use std::io::Write;

            child.stdin.take().unwrap().write_all(patch.as_bytes())?;
            child.wait_with_output()
        })
        .unwrap();

    assert!(
        output.status.success(),
        "stdout:\n{}\n\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    assert_eq!(
        std::fs::read_to_string(tempdir.path().join("created.txt")).unwrap(),
        "hello\n"
    );
}

#[test]
fn names_the_failed_action_for_patch_errors() {
    let tempdir = tempfile::tempdir().unwrap();
    let patch = "*** Begin Patch\n*** Update File: missing.txt\n@@\n-old\n+new\n*** End Patch\n";

    let output = apply_patch()
        .current_dir(tempdir.path())
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .and_then(|mut child| {
            use std::io::Write;

            child.stdin.take().unwrap().write_all(patch.as_bytes())?;
            child.wait_with_output()
        })
        .unwrap();

    assert!(!output.status.success());
    assert_eq!(String::from_utf8(output.stdout).unwrap(), "");
    assert!(
        String::from_utf8(output.stderr)
            .unwrap()
            .contains("failed to update `missing.txt`:")
    );
}

#[test]
fn reports_partial_success_after_a_runtime_failure() {
    let tempdir = tempfile::tempdir().unwrap();
    let blocked_parent = tempdir.path().join("blocked");
    std::fs::write(&blocked_parent, "not a directory\n").unwrap();
    let patch = "*** Begin Patch\n*** Add File: created.txt\n+created\n*** Add File: blocked/child.txt\n+blocked\n*** End Patch\n";

    let output = apply_patch()
        .current_dir(tempdir.path())
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .and_then(|mut child| {
            use std::io::Write;

            child.stdin.take().unwrap().write_all(patch.as_bytes())?;
            child.wait_with_output()
        })
        .unwrap();

    assert!(!output.status.success());
    assert_eq!(
        String::from_utf8(output.stdout).unwrap(),
        "Partial success. Updated the following files:\nA created.txt\n"
    );
    assert!(
        String::from_utf8(output.stderr)
            .unwrap()
            .contains("failed to add `blocked/child.txt`:")
    );
    assert_eq!(
        std::fs::read_to_string(tempdir.path().join("created.txt")).unwrap(),
        "created\n"
    );
    assert_eq!(
        std::fs::read_to_string(blocked_parent).unwrap(),
        "not a directory\n"
    );
}

#[test]
fn file_size_rejection_retains_partial_success_and_a_large_file_can_still_be_deleted() {
    use std::io::Write;
    use std::process::Stdio;

    let tempdir = tempfile::tempdir().unwrap();
    let oversized = tempdir.path().join("oversized.txt");
    std::fs::File::create(&oversized)
        .unwrap()
        .set_len(16 * 1024 * 1024 + 1)
        .unwrap();
    let mut child = apply_patch()
        .current_dir(tempdir.path())
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    child
        .stdin
        .take()
        .unwrap()
        .write_all(
            concat!(
                "*** Begin Patch\n",
                "*** Add File: first.txt\n+kept\n",
                "*** Update File: oversized.txt\n@@\n-missing\n+new\n",
                "*** End Patch\n",
            )
            .as_bytes(),
        )
        .unwrap();
    let output = child.wait_with_output().unwrap();
    assert!(!output.status.success());
    assert_eq!(
        String::from_utf8(output.stdout).unwrap(),
        "Partial success. Updated the following files:\nA first.txt\n"
    );
    assert!(
        String::from_utf8(output.stderr)
            .unwrap()
            .contains("16777216-byte limit")
    );
    assert_eq!(
        std::fs::metadata(&oversized).unwrap().len(),
        16 * 1024 * 1024 + 1
    );
    assert_eq!(
        std::fs::read_to_string(tempdir.path().join("first.txt")).unwrap(),
        "kept\n"
    );

    let mut child = apply_patch()
        .current_dir(tempdir.path())
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    child
        .stdin
        .take()
        .unwrap()
        .write_all(b"*** Begin Patch\n*** Delete File: oversized.txt\n*** End Patch\n")
        .unwrap();
    let output = child.wait_with_output().unwrap();
    assert!(
        output.status.success(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
    assert!(!oversized.exists());
}

#[tokio::test]
async fn input_size_rejection_does_not_wait_for_stdin_eof() {
    use std::process::Stdio;
    use std::time::Duration;
    use tokio::io::AsyncWriteExt;

    let tempdir = tempfile::tempdir().unwrap();
    let mut child = tokio::process::Command::from(apply_patch())
        .kill_on_drop(true)
        .current_dir(tempdir.path())
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    let mut producer = child.stdin.take().unwrap();
    producer
        .write_all(&vec![
            b'x';
            remote_exec_host::patch::MAX_PATCH_INPUT_BYTES + 1
        ])
        .await
        .unwrap();
    // Keep stdin open. The child must reject at its read budget instead of
    // waiting for this writer's EOF.
    let output = tokio::time::timeout(Duration::from_secs(5), child.wait_with_output())
        .await
        .expect("oversized stdin must be rejected without EOF")
        .unwrap();
    drop(producer);
    assert!(!output.status.success());
    assert!(
        String::from_utf8(output.stderr)
            .unwrap()
            .contains("patch input exceeds")
    );
    assert!(std::fs::read_dir(tempdir.path()).unwrap().next().is_none());
}
