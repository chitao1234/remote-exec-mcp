/// Configure unattended Windows error reporting before starting worker threads.
///
/// Children inherit this mode unless they explicitly request the default mode
/// or replace it themselves. Preserve any flags inherited from our own parent.
pub fn init_process_error_mode() {
    #[cfg(windows)]
    unsafe {
        use windows_sys::Win32::System::Diagnostics::Debug::{
            GetErrorMode, SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX, SetErrorMode,
        };

        let required = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
        let inherited = GetErrorMode();
        SetErrorMode(inherited | required);
    }
}

#[cfg(all(test, windows))]
mod tests {
    use super::init_process_error_mode;
    use std::io::Write;
    use std::process::Command;
    use windows_sys::Win32::System::Diagnostics::Debug::{
        GetErrorMode, SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX, SEM_NOOPENFILEERRORBOX,
        SetErrorMode,
    };
    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleA, GetProcAddress};

    const FIXTURE: &str = "process_error_mode::tests::startup_fixture";
    const STAGE: &str = "REMOTE_EXEC_ERROR_MODE_FIXTURE";
    const REQUIRED: u32 = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;

    fn fixture(stage: &str) -> Command {
        let mut command = Command::new(std::env::current_exe().unwrap());
        command
            .args(["--exact", FIXTURE, "--ignored", "--nocapture"])
            .env(STAGE, stage);
        command
    }

    fn running_under_wine() -> bool {
        unsafe {
            let ntdll = GetModuleHandleA(c"ntdll.dll".as_ptr().cast());
            !ntdll.is_null() && GetProcAddress(ntdll, c"wine_get_version".as_ptr().cast()).is_some()
        }
    }

    #[test]
    fn startup_preserves_inherited_flags_child_output_and_nonzero_exit() {
        if running_under_wine() {
            eprintln!(
                "Wine resets the child process error mode: skipping native inheritance assertions; \
                 initializer preservation, idempotence, stdout/stderr and exit status remain checked"
            );
        }
        // Process-wide settings must not affect other tests running in parallel.
        let result = fixture("initialize").output().unwrap();
        assert!(
            result.status.success(),
            "startup fixture failed: status={} stdout={} stderr={}",
            result.status,
            String::from_utf8_lossy(&result.stdout),
            String::from_utf8_lossy(&result.stderr)
        );
        assert!(String::from_utf8_lossy(&result.stdout).contains("child-stdout-ready"));
        assert!(String::from_utf8_lossy(&result.stderr).contains("child-stderr-ready"));
    }

    #[test]
    #[ignore = "isolated process fixture; invoked by startup error-mode test"]
    fn startup_fixture() {
        match std::env::var(STAGE).unwrap().as_str() {
            "initialize" => {
                unsafe {
                    SetErrorMode(0);
                }
                init_process_error_mode();
                let initialized = unsafe { GetErrorMode() };
                assert_eq!(initialized & REQUIRED, REQUIRED);
                assert_eq!(initialized & SEM_NOOPENFILEERRORBOX, 0);

                // This unrelated inherited flag must survive initialization.
                let inherited = initialized | SEM_NOOPENFILEERRORBOX;
                unsafe {
                    SetErrorMode(inherited);
                }
                init_process_error_mode();
                assert_eq!(unsafe { GetErrorMode() }, inherited);
                init_process_error_mode();
                assert_eq!(unsafe { GetErrorMode() }, inherited);

                let child = fixture("inherited-child").output().unwrap();
                assert_eq!(
                    child.status.code(),
                    Some(17),
                    "inherited child failed: stdout={} stderr={}",
                    String::from_utf8_lossy(&child.stdout),
                    String::from_utf8_lossy(&child.stderr)
                );
                std::io::stdout().write_all(&child.stdout).unwrap();
                std::io::stderr().write_all(&child.stderr).unwrap();
            }
            "inherited-child" => {
                // Do not initialize here: this checks native child inheritance.
                if !running_under_wine() {
                    let mode = unsafe { GetErrorMode() };
                    assert_eq!(mode & REQUIRED, REQUIRED, "inherited error mode: {mode:#x}");
                    assert_ne!(
                        mode & SEM_NOOPENFILEERRORBOX,
                        0,
                        "inherited error mode: {mode:#x}"
                    );
                }
                println!("child-stdout-ready");
                eprintln!("child-stderr-ready");
                std::io::stdout().flush().unwrap();
                std::io::stderr().flush().unwrap();
                std::process::exit(17);
            }
            other => panic!("unknown error-mode fixture stage {other}"),
        }
    }
}
