use std::collections::VecDeque;
use std::future::Future;
use std::io;
use std::pin::Pin;
use std::sync::{Arc, Mutex};
use std::task::{Context, Poll};

use remote_exec_proto::envelope::{EnvelopeError, decode_frame, encode_frame};
use remote_exec_proto::generated::contract::{MessageKind, limits};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, ReadBuf};

use super::{
    FrameError, FrameWrite, Framed, FramedRead, FramedWrite, flush_frame, read_frame, write_frame,
};

#[derive(Default)]
struct TransportState {
    input: VecDeque<u8>,
    eof: bool,
    read_error: Option<io::ErrorKind>,
    output: Vec<u8>,
    write_budget: usize,
    flush_ready: bool,
    write_error: Option<io::ErrorKind>,
    write_zero: bool,
    shutdown: bool,
    owned_pointers: Vec<usize>,
    uninitialized_reads: usize,
}

#[tokio::test(start_paused = true)]
async fn read_idle_timer_follows_progress_inside_an_envelope() {
    use std::time::Duration;
    use tokio::time::{Instant, advance};

    let io = ControlledIo::default();
    let mut stream = Framed::new(io.clone());
    let interval = Duration::from_secs(1);
    stream.set_read_idle_timeout(Instant::now() + interval, interval);
    let envelope = encode_frame(MessageKind::RawData, b"abc").unwrap();
    {
        let read = read_frame(&mut stream);
        tokio::pin!(read);
        assert!(futures_util::poll!(&mut read).is_pending());
        for byte in &envelope[..envelope.len() - 1] {
            advance(Duration::from_millis(750)).await;
            io.feed(&[*byte]);
            assert!(futures_util::poll!(&mut read).is_pending());
        }
        advance(Duration::from_millis(750)).await;
        io.feed(&envelope[envelope.len() - 1..]);
        assert_eq!(read.await.unwrap(), (MessageKind::RawData, b"abc".to_vec()));
    }

    let read = read_frame(&mut stream);
    tokio::pin!(read);
    io.feed(&envelope[..envelope.len() - 1]);
    assert!(futures_util::poll!(&mut read).is_pending());
    advance(interval).await;
    assert!(matches!(
        read.await,
        Err(FrameError::Io(error)) if error.kind() == io::ErrorKind::TimedOut
    ));
}

#[tokio::test(start_paused = true)]
async fn write_idle_timer_tracks_short_writes_and_expires_during_a_stalled_flush() {
    use std::time::Duration;
    use tokio::time::advance;

    let io = ControlledIo::default();
    let mut writer = FramedWrite::new(io.clone());
    let interval = Duration::from_secs(1);
    writer.set_write_idle_timeout(interval);
    let envelope = encode_frame(MessageKind::RawData, b"abc").unwrap();
    let write = write_frame(&mut writer, MessageKind::RawData, b"abc");
    tokio::pin!(write);
    assert!(futures_util::poll!(&mut write).is_pending());
    for _ in &envelope {
        advance(Duration::from_millis(750)).await;
        io.permit_write(1, false);
        assert!(futures_util::poll!(&mut write).is_pending());
    }
    assert_eq!(&io.output(), &envelope);
    advance(interval).await;
    assert!(matches!(
        write.await,
        Err(FrameError::Io(error)) if error.kind() == io::ErrorKind::TimedOut
    ));
}

#[test]
fn owned_admission_preserves_rejected_data_and_split_keeps_the_payload_allocation() {
    use bytes::Bytes;
    use remote_exec_proto::message_codec::MessageBody;

    let io = ControlledIo::default();
    let mut stream = Framed::new(io.clone()).with_owned_writer(|io, cx, chunks, limit| {
        io.0.lock()
            .unwrap()
            .owned_pointers
            .push(chunks.front().unwrap().as_ptr() as usize);
        super::write_borrowed(io, cx, chunks, limit)
    });
    let data = vec![b'x'; 127];
    let original = data.as_ptr() as usize;
    let expected = encode_frame(MessageKind::RawData, &data).unwrap();
    let mut body = MessageBody::new(data);
    stream
        .enqueue_owned_frame(MessageKind::RawData, &mut body)
        .unwrap();
    assert!(body.is_empty());
    let rejected = Bytes::from_static(b"next frame");
    let mut next = MessageBody::new(rejected.clone());
    assert!(matches!(
        stream.enqueue_owned_frame(MessageKind::RawData, &mut next),
        Err(FrameError::WritePending)
    ));
    assert_eq!(
        next.into_chunks().pop_front().unwrap().as_ptr(),
        rejected.as_ptr()
    );

    io.permit_write(1, false);
    cancel_pending(flush_frame(&mut stream));
    let (_, mut writer) = stream.into_split();
    io.permit_write(usize::MAX, true);
    ready(flush_frame(&mut writer)).unwrap();
    assert_eq!(io.output(), expected);
    assert!(io.0.lock().unwrap().owned_pointers.contains(&original));
}

#[derive(Clone, Default)]
struct ControlledIo(Arc<Mutex<TransportState>>);

impl ControlledIo {
    fn feed(&self, bytes: &[u8]) {
        self.0.lock().unwrap().input.extend(bytes);
    }

    fn eof(&self) {
        self.0.lock().unwrap().eof = true;
    }

    fn permit_write(&self, bytes: usize, flush_ready: bool) {
        let mut state = self.0.lock().unwrap();
        state.write_budget = bytes;
        state.flush_ready = flush_ready;
    }

    fn output(&self) -> Vec<u8> {
        self.0.lock().unwrap().output.clone()
    }
}

impl AsyncRead for ControlledIo {
    fn poll_read(
        self: Pin<&mut Self>,
        _: &mut Context<'_>,
        buffer: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        let mut state = self.0.lock().unwrap();
        if !state.input.is_empty() {
            if buffer.initialized().is_empty() {
                state.uninitialized_reads += 1;
            }
            // Deliberately short-read even when more input is available.
            let byte = state.input.pop_front().unwrap();
            buffer.put_slice(&[byte]);
            return Poll::Ready(Ok(()));
        }
        if let Some(kind) = state.read_error {
            return Poll::Ready(Err(kind.into()));
        }
        if state.eof {
            return Poll::Ready(Ok(()));
        }
        Poll::Pending
    }
}

#[test]
fn incomplete_large_frame_grows_only_with_received_bytes_and_preserves_spare_capacity() {
    let io = ControlledIo::default();
    let mut reader = FramedRead::new(io.clone());
    let body_size = 4 * 1024 * 1024;
    let header =
        remote_exec_proto::envelope::encode_header(MessageKind::RawData, body_size).unwrap();
    io.feed(&header);
    cancel_pending(read_frame(&mut reader));
    assert!(reader.receive.body.is_empty());
    assert!(reader.receive.body.capacity() <= 64 * 1024);

    io.feed(b"first bytes");
    cancel_pending(read_frame(&mut reader));
    assert_eq!(reader.receive.body, b"first bytes");
    assert!(reader.receive.body.capacity() <= 64 * 1024);
    assert_eq!(
        io.0.lock().unwrap().uninitialized_reads,
        b"first bytes".len()
    );
}

impl AsyncWrite for ControlledIo {
    fn poll_write(
        self: Pin<&mut Self>,
        _: &mut Context<'_>,
        bytes: &[u8],
    ) -> Poll<io::Result<usize>> {
        let mut state = self.0.lock().unwrap();
        if let Some(kind) = state.write_error {
            return Poll::Ready(Err(kind.into()));
        }
        if state.write_zero {
            return Poll::Ready(Ok(0));
        }
        if state.write_budget == 0 {
            return Poll::Pending;
        }
        let amount = bytes.len().min(state.write_budget).min(3);
        state.output.extend_from_slice(&bytes[..amount]);
        state.write_budget -= amount;
        Poll::Ready(Ok(amount))
    }

    fn poll_flush(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<io::Result<()>> {
        if self.0.lock().unwrap().flush_ready {
            Poll::Ready(Ok(()))
        } else {
            Poll::Pending
        }
    }

    fn poll_shutdown(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<io::Result<()>> {
        self.0.lock().unwrap().shutdown = true;
        Poll::Ready(Ok(()))
    }
}

fn ready<F: Future>(future: F) -> F::Output {
    let mut future = std::pin::pin!(future);
    match poll_until_stalled(future.as_mut()) {
        Poll::Ready(result) => result,
        Poll::Pending => panic!("controlled operation unexpectedly blocked"),
    }
}

fn cancel_pending<F: Future>(future: F) {
    let mut future = std::pin::pin!(future);
    assert!(poll_until_stalled(future.as_mut()).is_pending());
}

fn poll_until_stalled<F: Future>(mut future: Pin<&mut F>) -> Poll<F::Output> {
    use std::sync::atomic::{AtomicBool, Ordering};
    struct Flag(AtomicBool);
    impl std::task::Wake for Flag {
        fn wake(self: Arc<Self>) {
            self.0.store(true, Ordering::SeqCst);
        }
        fn wake_by_ref(self: &Arc<Self>) {
            self.0.store(true, Ordering::SeqCst);
        }
    }
    let flag = Arc::new(Flag(AtomicBool::new(false)));
    let waker = std::task::Waker::from(flag.clone());
    let mut context = Context::from_waker(&waker);
    loop {
        flag.0.store(false, Ordering::SeqCst);
        let result = future.as_mut().poll(&mut context);
        if result.is_ready() || !flag.0.load(Ordering::SeqCst) {
            return result;
        }
    }
}

fn frames() -> Vec<(MessageKind, Vec<u8>)> {
    vec![
        (MessageKind::ExecProgress, br#"{"sequence":7}"#.to_vec()),
        (MessageKind::RawData, Vec::new()),
        (
            MessageKind::RawData,
            (0..200).map(|value| value as u8).collect(),
        ),
        (
            MessageKind::ExecOutputChunk,
            "{\"text\":\"输出🦀\"}".as_bytes().to_vec(),
        ),
    ]
}

#[test]
fn cancelled_reads_resume_at_every_byte_without_consuming_the_next_frame() {
    let next = encode_frame(MessageKind::EntryEnd, b"{}").unwrap();
    for (kind, body) in frames() {
        let wire = encode_frame(kind, &body).unwrap();
        for cut in 0..wire.len() {
            let io = ControlledIo::default();
            let mut reader = FramedRead::new(io.clone());
            io.feed(&wire[..cut]);
            cancel_pending(read_frame(&mut reader));
            cancel_pending(read_frame(&mut reader));
            io.feed(&wire[cut..]);
            io.feed(&next);
            assert_eq!(
                ready(read_frame(&mut reader)).unwrap(),
                (kind, body.clone()),
                "cut {cut}"
            );
            assert_eq!(
                ready(read_frame(&mut reader)).unwrap(),
                (MessageKind::EntryEnd, b"{}".to_vec())
            );
            cancel_pending(read_frame(&mut reader));
        }
    }
}

#[test]
fn each_byte_can_arrive_in_a_separate_cancelled_wait() {
    for (kind, body) in frames() {
        let io = ControlledIo::default();
        let mut reader = FramedRead::new(io.clone());
        let wire = encode_frame(kind, &body).unwrap();
        for (index, &byte) in wire.iter().enumerate() {
            io.feed(&[byte]);
            if index + 1 < wire.len() {
                cancel_pending(read_frame(&mut reader));
            } else {
                assert_eq!(
                    ready(read_frame(&mut reader)).unwrap(),
                    (kind, body.clone())
                );
            }
        }
    }
}

#[test]
fn eof_and_reset_at_every_byte_never_deliver_an_incomplete_frame() {
    for (kind, body) in frames() {
        let wire = encode_frame(kind, &body).unwrap();
        for cut in 0..wire.len() {
            for reset in [false, true] {
                let io = ControlledIo::default();
                io.feed(&wire[..cut]);
                let mut reader = FramedRead::new(io.clone());
                cancel_pending(read_frame(&mut reader));
                if reset {
                    io.0.lock().unwrap().read_error = Some(io::ErrorKind::ConnectionReset);
                } else {
                    io.eof();
                }
                let error = ready(read_frame(&mut reader)).unwrap_err();
                match (reset, cut, error) {
                    (true, _, FrameError::Io(error)) => {
                        assert_eq!(error.kind(), io::ErrorKind::ConnectionReset)
                    }
                    (false, 0, FrameError::Eof) | (false, 1.., FrameError::Truncated) => {}
                    (_, _, other) => panic!("wrong error at cut {cut}: {other:?}"),
                }
                // More bytes cannot silently resynchronize a failed stream.
                io.feed(&wire);
                assert!(matches!(
                    ready(read_frame(&mut reader)),
                    Err(FrameError::Unusable)
                ));
            }
        }
    }
}

#[test]
fn clean_eof_after_complete_frames_is_distinct_from_truncation() {
    let io = ControlledIo::default();
    let mut reader = FramedRead::new(io.clone());
    for (kind, body) in frames() {
        io.feed(&encode_frame(kind, &body).unwrap());
    }
    io.eof();
    for (kind, body) in frames() {
        assert_eq!(ready(read_frame(&mut reader)).unwrap(), (kind, body));
    }
    assert!(matches!(
        ready(read_frame(&mut reader)),
        Err(FrameError::Eof)
    ));
}

#[test]
fn buffered_and_async_decoders_reject_the_same_invalid_frames() {
    let cases = vec![
        (vec![0], EnvelopeError::TooLarge),
        (vec![0x81, 0, 1], EnvelopeError::InvalidVarint),
        (vec![0x80, 0, 1], EnvelopeError::InvalidVarint),
        (vec![0x80; 10], EnvelopeError::InvalidVarint),
        (
            {
                let mut bytes = vec![0xff; 9];
                bytes.push(2);
                bytes
            },
            EnvelopeError::InvalidVarint,
        ),
        // Ordinary 8 MiB + 1 is rejected once its kind is known.
        (
            vec![0x81, 0x80, 0x80, 0x04, MessageKind::RawData.id()],
            EnvelopeError::TooLarge,
        ),
        // The absolute 32 MiB + 1 cap is rejected from the prefix alone.
        (vec![0x81, 0x80, 0x80, 0x10], EnvelopeError::TooLarge),
        (vec![1, 0xfe], EnvelopeError::InvalidKind),
    ];
    for (bytes, expected) in cases {
        assert_eq!(decode_frame(&bytes).unwrap_err(), expected);
        let io = ControlledIo::default();
        io.feed(&bytes);
        let mut reader = FramedRead::new(io.clone());
        let actual = ready(read_frame(&mut reader)).unwrap_err();
        assert!(matches!(
            (expected, actual),
            (EnvelopeError::TooLarge, FrameError::TooLarge)
                | (EnvelopeError::InvalidVarint, FrameError::InvalidVarint)
                | (EnvelopeError::InvalidKind, FrameError::InvalidKind)
        ));
        // A framing error is final even if a valid frame is already buffered.
        io.feed(&encode_frame(MessageKind::ExecProgress, b"{}").unwrap());
        assert!(matches!(
            ready(read_frame(&mut reader)),
            Err(FrameError::Unusable)
        ));
    }
}

#[test]
fn large_frame_boundary_and_seeded_fragmentation_preserve_content() {
    let body: Vec<u8> = (0..64 * 1024).map(|index| (index % 251) as u8).collect();
    let wire = encode_frame(MessageKind::RawData, &body).unwrap();
    let io = ControlledIo::default();
    let mut reader = FramedRead::new(io.clone());
    let mut offset = 0;
    let mut seed = 0x18273645u32;
    while offset < wire.len() {
        seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
        let end = (offset + 1 + (seed as usize % 1024)).min(wire.len());
        io.feed(&wire[offset..end]);
        offset = end;
        if offset < wire.len() {
            cancel_pending(read_frame(&mut reader));
        }
    }
    assert_eq!(
        ready(read_frame(&mut reader)).unwrap(),
        (MessageKind::RawData, body)
    );
    assert!(limits::MAX_ENVELOPE_BYTES >= wire.len() as u64);
}

#[test]
fn cancelled_writes_resume_at_every_byte_and_flush_without_reenqueue() {
    for (kind, body) in frames() {
        let wire = encode_frame(kind, &body).unwrap();
        for cut in 0..=wire.len() {
            let io = ControlledIo::default();
            let mut writer = FramedWrite::new(io.clone());
            io.permit_write(cut, false);
            cancel_pending(write_frame(&mut writer, kind, &body));
            assert_eq!(io.output(), wire[..cut], "cut {cut}");
            assert!(writer.frame_pending());
            assert!(matches!(
                ready(write_frame(&mut writer, kind, &body)),
                Err(FrameError::WritePending)
            ));
            assert_eq!(io.output(), wire[..cut]);
            io.permit_write(usize::MAX, true);
            ready(flush_frame(&mut writer)).unwrap();
            assert!(!writer.frame_pending());
            assert_eq!(io.output(), wire, "resumed cut {cut}");
            ready(flush_frame(&mut writer)).unwrap();
            assert_eq!(io.output(), wire, "empty flush cannot duplicate a frame");
            let next = encode_frame(MessageKind::EntryEnd, b"{}").unwrap();
            ready(write_frame(&mut writer, MessageKind::EntryEnd, b"{}")).unwrap();
            assert_eq!(io.output(), [wire.clone(), next].concat());
        }
    }
}

#[test]
fn write_zero_and_reset_poison_the_frame_without_claiming_success() {
    for kind in [io::ErrorKind::WriteZero, io::ErrorKind::ConnectionReset] {
        let io = ControlledIo::default();
        let mut writer = FramedWrite::new(io.clone());
        io.permit_write(2, false);
        cancel_pending(write_frame(&mut writer, MessageKind::ExecProgress, b"{}"));
        if kind == io::ErrorKind::WriteZero {
            io.0.lock().unwrap().write_zero = true;
        } else {
            io.0.lock().unwrap().write_error = Some(kind);
        }
        match ready(flush_frame(&mut writer)).unwrap_err() {
            FrameError::Io(error) => assert_eq!(error.kind(), kind),
            other => panic!("unexpected frame write error: {other:?}"),
        }
        assert_eq!(io.output().len(), 2);
        assert!(matches!(
            ready(flush_frame(&mut writer)),
            Err(FrameError::Unusable)
        ));
        assert!(matches!(
            ready(write_frame(&mut writer, MessageKind::ExecProgress, b"{}")),
            Err(FrameError::Unusable)
        ));
        assert_eq!(io.output().len(), 2);
    }
}

#[test]
fn splitting_a_stream_preserves_both_partial_frame_states() {
    let inbound = encode_frame(MessageKind::ExecProgress, b"{}").unwrap();
    let outbound = encode_frame(MessageKind::ReplayInfo, b"{\"sequence\":1}").unwrap();
    for cut in 1..inbound.len() {
        let io = ControlledIo::default();
        let mut stream = Framed::new(io.clone());
        io.feed(&inbound[..cut]);
        cancel_pending(read_frame(&mut stream));
        io.permit_write(cut, false);
        cancel_pending(write_frame(
            &mut stream,
            MessageKind::ReplayInfo,
            b"{\"sequence\":1}",
        ));
        let (mut reader, mut writer) = stream.into_split();
        io.feed(&inbound[cut..]);
        io.permit_write(usize::MAX, true);
        assert_eq!(
            ready(read_frame(&mut reader)).unwrap(),
            (MessageKind::ExecProgress, b"{}".to_vec())
        );
        ready(flush_frame(&mut writer)).unwrap();
        assert_eq!(io.output(), outbound);
    }
}

#[test]
fn raw_forwarding_cannot_bypass_a_partial_frame_but_works_at_boundaries() {
    let io = ControlledIo::default();
    let mut stream = Framed::new(io.clone());
    let wire = encode_frame(MessageKind::ForwardAccept, b"{}").unwrap();
    io.feed(&wire[..2]);
    cancel_pending(read_frame(&mut stream));
    let mut byte = [0u8; 1];
    assert_eq!(
        ready(stream.read(&mut byte)).unwrap_err().kind(),
        io::ErrorKind::InvalidData
    );
    io.feed(&wire[2..]);
    io.feed(b"raw");
    assert_eq!(
        ready(read_frame(&mut stream)).unwrap(),
        (MessageKind::ForwardAccept, b"{}".to_vec())
    );
    let mut raw = [0u8; 3];
    ready(stream.read_exact(&mut raw)).unwrap();
    assert_eq!(&raw, b"raw");
    io.permit_write(2, false);
    cancel_pending(write_frame(&mut stream, MessageKind::ForwardDial, b"{}"));
    assert_eq!(
        ready(stream.write(b"raw")).unwrap_err().kind(),
        io::ErrorKind::InvalidData
    );
    io.permit_write(usize::MAX, true);
    ready(flush_frame(&mut stream)).unwrap();
    ready(stream.write_all(b"raw")).unwrap();
    assert_eq!(
        io.output(),
        [
            encode_frame(MessageKind::ForwardDial, b"{}").unwrap(),
            b"raw".to_vec()
        ]
        .concat()
    );
    ready(stream.shutdown()).unwrap();
    assert!(io.0.lock().unwrap().shutdown);
}

#[test]
fn piece_then_whole_frame_read_poison_the_receiver() {
    let io = ControlledIo::default();
    let data = vec![b'a'; 64 * 1024 + 1];
    let wire = encode_frame(MessageKind::RawData, &data).unwrap();
    let mut reader = FramedRead::new(io.clone());
    io.feed(&wire[..wire.len() - 1]);
    let first = ready(super::read_frame_piece(&mut reader)).unwrap();
    assert!(first.first && !first.end);
    assert_eq!(first.body, data[..data.len() - 1]);
    io.feed(&wire[wire.len() - 1..]);
    assert!(matches!(
        ready(read_frame(&mut reader)),
        Err(FrameError::Unusable)
    ));
    assert!(matches!(
        ready(super::read_frame_piece(&mut reader)),
        Err(FrameError::Unusable)
    ));
}

#[test]
fn higher_minor_rejects_reads_and_keeps_unsent_writes_reusable() {
    let fixture = MessageKind::ImageReadComplete;
    super::TEST_MESSAGE_MINOR.with(|minor| minor.set(Some((fixture, 1))));
    let io = ControlledIo::default();
    io.feed(&encode_frame(fixture, b"fixture").unwrap());
    let mut reader = FramedRead::new(io.clone());
    let mut writer = FramedWrite::new(io.clone());
    assert!(
        matches!(ready(read_frame(&mut reader)), Err(FrameError::UnsupportedMinor { kind, minor: 0 }) if kind == fixture)
    );
    assert!(matches!(
        ready(read_frame(&mut reader)),
        Err(FrameError::Unusable)
    ));
    let mut body = remote_exec_proto::message_codec::MessageBody::new(b"fixture".as_slice());
    assert!(
        matches!(writer.enqueue_owned_frame(fixture, &mut body), Err(FrameError::UnsupportedMinor { kind, minor: 0 }) if kind == fixture)
    );
    assert_eq!(body.len(), 7);
    assert!(!writer.frame_pending());

    io.permit_write(usize::MAX, true);
    ready(write_frame(&mut writer, MessageKind::ExecProgress, b"ok")).unwrap();
    assert_eq!(
        io.output(),
        encode_frame(MessageKind::ExecProgress, b"ok").unwrap()
    );
    let accepted = ControlledIo::default();
    accepted.feed(&encode_frame(fixture, b"fixture").unwrap());
    let mut reader = Framed::new(accepted).with_protocol_minor(1);
    assert_eq!(
        ready(read_frame(&mut reader)).unwrap(),
        (fixture, b"fixture".to_vec())
    );
    super::TEST_MESSAGE_MINOR.with(|minor| minor.set(None));
}

#[test]
fn invalid_outbound_length_never_enters_the_send_queue() {
    let io = ControlledIo::default();
    let mut writer = FramedWrite::new(io.clone());
    let oversized = vec![0; limits::MAX_ENVELOPE_BYTES as usize];
    assert!(matches!(
        ready(write_frame(&mut writer, MessageKind::RawData, &oversized)),
        Err(FrameError::Encode(EnvelopeError::TooLarge))
    ));
    assert!(!writer.frame_pending());
    assert!(io.output().is_empty());
    io.permit_write(usize::MAX, true);
    ready(write_frame(&mut writer, MessageKind::ExecProgress, b"{}")).unwrap();
    assert_eq!(
        io.output(),
        encode_frame(MessageKind::ExecProgress, b"{}").unwrap()
    );
}

#[test]
fn oversized_length_is_rejected_before_allocating_a_body() {
    use super::FrameRead;
    // Canonical varint of a 20 MiB envelope, followed by its message kind.
    let header = [0x81, 0x80, 0x80, 0x0a, MessageKind::RawData.id()];
    let io = ControlledIo::default();
    let mut reader = FramedRead::new(io.clone());
    io.feed(&header[..header.len() - 2]);
    cancel_pending(read_frame(&mut reader));
    assert_eq!(reader.receive.body.capacity(), 0);
    io.feed(&header[header.len() - 2..]);
    assert!(matches!(
        ready(read_frame(&mut reader)),
        Err(FrameError::TooLarge)
    ));
    assert_eq!(reader.receive.body.capacity(), 0);
    assert_eq!(FrameRead::protocol_minor(&reader), 0);
}

#[tokio::test]
async fn large_frames_survive_cancelled_reads() {
    let payload = vec![0xa5; 4 * 1024 * 1024];
    let wire = encode_frame(MessageKind::RawData, &payload).unwrap();
    let io = ControlledIo::default();
    let mut reader = FramedRead::new(io.clone());
    for part in wire.chunks(128 * 1024) {
        io.feed(part);
        if part.as_ptr_range().end == wire.as_ptr_range().end {
            break;
        }
        cancel_pending(read_frame(&mut reader));
    }
    // The reader voluntarily yields for scheduling fairness even with input
    // ready. Use the runtime so that self-wakes are polled to completion.
    assert_eq!(
        read_frame(&mut reader).await.unwrap(),
        (MessageKind::RawData, payload)
    );
}

#[test]
fn long_incomplete_prefix_can_be_paused_but_is_never_accepted_at_eof() {
    for cut in 1..10 {
        let io = ControlledIo::default();
        let mut reader = FramedRead::new(io.clone());
        for _ in 0..cut {
            io.feed(&[0x80]);
            cancel_pending(read_frame(&mut reader));
        }
        io.eof();
        assert!(matches!(
            ready(read_frame(&mut reader)),
            Err(FrameError::Truncated)
        ));
    }
    assert_eq!(
        remote_exec_proto::envelope::decode_length(&[0x80; 10]),
        Err(EnvelopeError::InvalidVarint)
    );
}

#[tokio::test]
async fn negotiated_minor_survives_stream_split() {
    let (io, _peer) = tokio::io::duplex(32);
    let stream = super::Framed::new(io).with_protocol_minor(7);
    assert_eq!(super::FrameRead::protocol_minor(&stream), 7);
    let (reader, writer) = stream.into_split();
    assert_eq!(super::FrameRead::protocol_minor(&reader), 7);
    assert_eq!(super::FrameWrite::protocol_minor(&writer), 7);
}

#[tokio::test]
async fn unbound_streams_use_the_bootstrap_baseline() {
    use super::{FrameRead, FrameWrite, Framed, FramedRead, FramedWrite};
    let (io, _) = tokio::io::duplex(32);
    let stream = Framed::new(io);
    assert_eq!(FrameRead::protocol_minor(&stream), 0);
    assert_eq!(FrameWrite::protocol_minor(&stream), 0);
    let (io, _) = tokio::io::duplex(32);
    assert_eq!(FrameRead::protocol_minor(&FramedRead::new(io)), 0);
    let (io, _) = tokio::io::duplex(32);
    assert_eq!(FrameWrite::protocol_minor(&FramedWrite::new(io)), 0);
}
