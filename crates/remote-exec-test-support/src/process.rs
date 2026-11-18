//! Normal child teardown for fixtures. Crash tests keep their explicit kill path.

use std::time::Duration;

pub fn configure_process_group(command: &mut tokio::process::Command) {
    #[cfg(windows)]
    {
        use windows_sys::Win32::System::Console::{
            AllocConsole, GetConsoleCP, GetStdHandle, STD_ERROR_HANDLE, STD_INPUT_HANDLE,
            STD_OUTPUT_HANDLE, SetStdHandle,
        };

        static CONSOLE: std::sync::Once = std::sync::Once::new();
        CONSOLE.call_once(|| {
            if unsafe { GetConsoleCP() } != 0 {
                return;
            }
            // A process group only receives console events when its caller and
            // children share a console. Test runners may have only redirected
            // pipes. Keep the console for the process lifetime.
            let handles = [STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE]
                .map(|kind| (kind, unsafe { GetStdHandle(kind) }));
            assert_ne!(
                unsafe { AllocConsole() },
                0,
                "allocate fixture console: {}",
                std::io::Error::last_os_error()
            );
            // AllocConsole initializes console stdio handles. Preserve the
            // runner's pipes so test output and child capture keep working.
            for (kind, handle) in handles {
                assert_ne!(
                    unsafe { SetStdHandle(kind, handle) },
                    0,
                    "restore fixture standard handle: {}",
                    std::io::Error::last_os_error()
                );
            }
        });
        command.creation_flags(0x0000_0200); // CREATE_NEW_PROCESS_GROUP
    }
    #[cfg(not(windows))]
    let _ = command;
}

pub async fn shutdown_child(child: &mut tokio::process::Child) {
    if let Some(status) = child.try_wait().expect("query fixture child") {
        assert!(
            status.success(),
            "fixture child exited unsuccessfully: {status}"
        );
        return;
    }
    let pid = child.id().expect("running fixture child has a pid");
    #[cfg(unix)]
    assert!(
        tokio::process::Command::new("kill")
            .arg("-TERM")
            .arg(pid.to_string())
            .status()
            .await
            .expect("signal fixture child")
            .success(),
        "could not request shutdown of fixture child {pid}"
    );
    #[cfg(windows)]
    {
        use windows_sys::Win32::System::Console::{CTRL_BREAK_EVENT, GenerateConsoleCtrlEvent};
        assert_ne!(
            unsafe { GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid) },
            0,
            "could not request shutdown of fixture child {pid}: {}",
            std::io::Error::last_os_error()
        );
    }
    let status = match tokio::time::timeout(Duration::from_secs(15), child.wait()).await {
        Ok(result) => result.expect("wait for fixture child"),
        Err(_) => {
            let _ = child.kill().await;
            panic!("fixture child {pid} did not complete graceful shutdown within 15s");
        }
    };
    assert!(
        status.success(),
        "fixture child exited unsuccessfully: {status}"
    );
}
