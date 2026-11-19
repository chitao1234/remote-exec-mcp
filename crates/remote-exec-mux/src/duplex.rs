//! A single owner can advance both framed directions without a reader task.

use crate::{FrameError, FrameRead, FrameWrite};
use remote_exec_proto::generated::contract::MessageKind;
use std::{
    pin::Pin,
    task::{Context, Poll},
};

pub type FrameResult = Result<(MessageKind, Vec<u8>), FrameError>;

pub struct DuplexProgress {
    pub frame: Option<FrameResult>,
    pub flushed: Option<Result<(), FrameError>>,
}

/// Poll both directions even when either one is ready. Admission of the next
/// producer item and interpretation of simultaneous results remain with callers.
pub fn poll_duplex<S: FrameRead + FrameWrite>(
    stream: &mut S,
    cx: &mut Context<'_>,
    read: bool,
) -> Poll<DuplexProgress> {
    let frame = if read {
        ready_value(Pin::new(&mut *stream).poll_frame(cx))
    } else {
        None
    };
    let flushed = if stream.frame_pending() {
        ready_value(Pin::new(&mut *stream).poll_flush_frame(cx))
    } else {
        None
    };
    if frame.is_some() || flushed.is_some() {
        Poll::Ready(DuplexProgress { frame, flushed })
    } else {
        Poll::Pending
    }
}

fn ready_value<T>(value: Poll<T>) -> Option<T> {
    match value {
        Poll::Ready(value) => Some(value),
        Poll::Pending => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Framed, read_frame, write_frame};

    #[tokio::test]
    async fn ready_input_and_output_both_advance_in_the_same_visit() {
        let (local, peer) = tokio::io::duplex(1024);
        let mut local = Framed::new(local);
        let mut peer = Framed::new(peer);
        write_frame(&mut peer, MessageKind::RawData, b"incoming")
            .await
            .unwrap();
        local
            .enqueue_frame(MessageKind::RawData, b"outgoing")
            .unwrap();
        let progress = std::future::poll_fn(|cx| poll_duplex(&mut local, cx, true)).await;
        assert_eq!(
            progress.frame.unwrap().unwrap(),
            (MessageKind::RawData, b"incoming".to_vec())
        );
        progress.flushed.unwrap().unwrap();
        assert!(!local.frame_pending());
        assert_eq!(
            read_frame(&mut peer).await.unwrap(),
            (MessageKind::RawData, b"outgoing".to_vec())
        );
    }
}
