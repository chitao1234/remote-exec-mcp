use std::io::{self, IsTerminal};
use std::os::windows::io::{AsRawHandle, RawHandle};
use std::time::Duration;

use remote_exec_proto::rpc::ExecPtySize;
use windows_sys::Win32::System::Console::{
    CONSOLE_SCREEN_BUFFER_INFO, DISABLE_NEWLINE_AUTO_RETURN, ENABLE_ECHO_INPUT, ENABLE_LINE_INPUT,
    ENABLE_PROCESSED_INPUT, ENABLE_VIRTUAL_TERMINAL_INPUT, ENABLE_VIRTUAL_TERMINAL_PROCESSING,
    GetConsoleMode, GetConsoleScreenBufferInfo, SetConsoleMode,
};

pub(super) async fn detach() -> io::Result<()> {
    tokio::signal::windows::ctrl_break()?.recv().await;
    Ok(())
}

struct Mode {
    input: bool,
    saved: u32,
}

impl Mode {
    fn set(input: bool, enable: u32, disable: u32) -> io::Result<Self> {
        let handle = console_handle(input);
        let mut saved = 0;
        if unsafe { GetConsoleMode(handle, &mut saved) } == 0
            || unsafe { SetConsoleMode(handle, (saved | enable) & !disable) } == 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(Self { input, saved })
    }
}

impl Drop for Mode {
    fn drop(&mut self) {
        unsafe { SetConsoleMode(console_handle(self.input), self.saved) };
    }
}

fn console_handle(input: bool) -> RawHandle {
    if input {
        io::stdin().as_raw_handle()
    } else {
        io::stdout().as_raw_handle()
    }
}

pub(super) struct RawTerminal {
    _input: Option<Mode>,
    _output: Option<Mode>,
}

impl RawTerminal {
    pub(super) fn new(interactive: bool) -> io::Result<Self> {
        let output = io::stdout()
            .is_terminal()
            .then(|| {
                Mode::set(
                    false,
                    ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN,
                    0,
                )
            })
            .transpose()?;
        let input = interactive
            .then(|| {
                Mode::set(
                    true,
                    ENABLE_VIRTUAL_TERMINAL_INPUT,
                    ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT,
                )
            })
            .transpose()?;
        Ok(Self {
            _input: input,
            _output: output,
        })
    }
}

pub(super) fn size() -> Option<ExecPtySize> {
    let mut info = std::mem::MaybeUninit::<CONSOLE_SCREEN_BUFFER_INFO>::uninit();
    if unsafe { GetConsoleScreenBufferInfo(console_handle(false), info.as_mut_ptr()) } == 0 {
        return None;
    }
    let window = unsafe { info.assume_init() }.srWindow;
    let rows = u16::try_from(i32::from(window.Bottom) - i32::from(window.Top) + 1).ok()?;
    let cols = u16::try_from(i32::from(window.Right) - i32::from(window.Left) + 1).ok()?;
    (rows != 0 && cols != 0).then_some(ExecPtySize { rows, cols })
}

pub(super) struct Resize(Option<tokio::time::Interval>);

impl Resize {
    pub(super) fn new(interactive: bool) -> io::Result<Self> {
        let interval = (interactive && io::stdout().is_terminal()).then(|| {
            let mut interval = tokio::time::interval(Duration::from_millis(100));
            interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
            interval
        });
        Ok(Self(interval))
    }

    pub(super) async fn changed(&mut self) {
        match &mut self.0 {
            Some(interval) => {
                interval.tick().await;
            }
            None => std::future::pending().await,
        }
    }
}

pub(super) struct Interrupt(tokio::signal::windows::CtrlC);

impl Interrupt {
    pub(super) fn new() -> io::Result<Self> {
        tokio::signal::windows::ctrl_c().map(Self)
    }

    pub(super) async fn recv(&mut self) {
        self.0.recv().await;
    }
}
