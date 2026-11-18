//! One-shot native waits use the Windows shared wait pool. Callback context and
//! the waited handle stay owned until unregister has joined the short callback.

use std::io;
use std::os::windows::io::{AsRawHandle, OwnedHandle};
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};

use tokio::sync::{Notify, futures::OwnedNotified};
use windows_sys::Win32::Foundation::{HANDLE, INVALID_HANDLE_VALUE};
use windows_sys::Win32::System::Threading::{
    INFINITE, RegisterWaitForSingleObject, UnregisterWaitEx, WT_EXECUTEONLYONCE,
};

pub(crate) struct NativeWait {
    object: Option<OwnedHandle>,
    registration: HANDLE,
    context: Option<Arc<Notify>>,
    notification: Pin<Box<OwnedNotified>>,
}

// The callback only uses the stable shared Notify, never Rust owner state. The
// registration is unregistered and joined before that context or object is freed.
unsafe impl Send for NativeWait {}

unsafe extern "system" fn notified(context: *mut std::ffi::c_void, _: bool) {
    let notification = unsafe { &*context.cast::<Notify>() };
    notification.notify_one();
}

impl NativeWait {
    pub(crate) fn new(object: OwnedHandle) -> io::Result<Self> {
        let context = Arc::new(Notify::new());
        let notification = Box::pin(context.clone().notified_owned());
        let mut registration = std::ptr::null_mut();
        if unsafe {
            RegisterWaitForSingleObject(
                &mut registration,
                object.as_raw_handle(),
                Some(notified),
                Arc::as_ptr(&context).cast_mut().cast(),
                INFINITE,
                WT_EXECUTEONLYONCE,
            )
        } == 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(Self {
            object: Some(object),
            registration,
            context: Some(context),
            notification,
        })
    }

    pub(crate) fn raw_handle(&self) -> HANDLE {
        self.object
            .as_ref()
            .expect("registered native wait")
            .as_raw_handle()
    }
}

impl Future for NativeWait {
    type Output = ();

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<()> {
        self.notification.as_mut().poll(cx)
    }
}

impl Drop for NativeWait {
    fn drop(&mut self) {
        // This does not wait for the target to signal. It only drains a callback
        // already queued/running, whose sole action is the nonblocking Notify.
        if unsafe { UnregisterWaitEx(self.registration, INVALID_HANDLE_VALUE) } == 0 {
            // A valid one-shot registration must be unregisterable. If the OS
            // rejects it, keep its borrowed context/handle alive rather than
            // freeing memory still reachable by a native callback.
            tracing::error!(error = %io::Error::last_os_error(), "failed to unregister native exec wait");
            std::mem::forget(self.context.take());
            std::mem::forget(self.object.take());
        }
    }
}
