//! Async envelope framing over a mux stream.

use remote_exec_proto::envelope::{EnvelopeError, encode_frame};
use remote_exec_proto::generated::contract::{MessageKind, limits};
use serde::Serialize;
use serde::de::DeserializeOwned;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt};

/// A framing or stream-read failure.
#[derive(Debug, thiserror::Error)]
pub enum FrameError {
    /// The peer closed the stream between frames.
    #[error("stream closed")]
    Eof,
    /// The stream ended inside a frame.
    #[error("truncated frame")]
    Truncated,
    /// The declared frame length is zero or above the configured maximum.
    #[error("frame length is out of range")]
    TooLarge,
    /// The message kind is unknown.
    #[error("unknown message kind")]
    InvalidKind,
    /// The varint prefix is malformed.
    #[error("invalid frame length prefix")]
    InvalidVarint,
    /// The final frame buffer exceeded the configured maximum.
    #[error("frame encoding failed: {0:?}")]
    Encode(EnvelopeError),
    /// I/O failed.
    #[error("frame I/O error: {0}")]
    Io(#[from] std::io::Error),
}

/// Write one envelope frame and flush it.
pub async fn write_frame<W>(
    writer: &mut W,
    kind: MessageKind,
    body: &[u8],
) -> Result<(), FrameError>
where
    W: AsyncWrite + Unpin,
{
    let frame = encode_frame(kind, body).map_err(FrameError::Encode)?;
    writer.write_all(&frame).await?;
    writer.flush().await?;
    Ok(())
}

/// Write one JSON body as an envelope frame.
pub async fn write_json<W, T>(
    writer: &mut W,
    kind: MessageKind,
    value: &T,
) -> Result<(), FrameError>
where
    W: AsyncWrite + Unpin,
    T: Serialize,
{
    let body = serde_json::to_vec(value)
        .map_err(|err| FrameError::Io(std::io::Error::new(std::io::ErrorKind::InvalidData, err)))?;
    write_frame(writer, kind, &body).await
}

/// Read one envelope frame. Clean EOF before the first byte is `FrameError::Eof`.
pub async fn read_frame<R>(reader: &mut R) -> Result<(MessageKind, Vec<u8>), FrameError>
where
    R: AsyncRead + Unpin,
{
    let length = read_varint(reader).await?;
    if length == 0 || length > limits::MAX_ENVELOPE_BYTES {
        return Err(FrameError::TooLarge);
    }
    let length = usize::try_from(length).map_err(|_| FrameError::TooLarge)?;
    let mut body = vec![0u8; length];
    reader.read_exact(&mut body).await.map_err(|err| {
        if err.kind() == std::io::ErrorKind::UnexpectedEof {
            FrameError::Truncated
        } else {
            FrameError::Io(err)
        }
    })?;
    let kind = MessageKind::from_id(body[0]).ok_or(FrameError::InvalidKind)?;
    body.remove(0);
    Ok((kind, body))
}

/// Read one frame and decode its body as JSON.
pub async fn read_json<R, T>(reader: &mut R) -> Result<(MessageKind, T), FrameError>
where
    R: AsyncRead + Unpin,
    T: DeserializeOwned,
{
    let (kind, body) = read_frame(reader).await?;
    let value = serde_json::from_slice(&body)
        .map_err(|err| FrameError::Io(std::io::Error::new(std::io::ErrorKind::InvalidData, err)))?;
    Ok((kind, value))
}

async fn read_varint<R>(reader: &mut R) -> Result<u64, FrameError>
where
    R: AsyncRead + Unpin,
{
    let mut value = 0u64;
    let mut shift = 0u32;
    for index in 0..10 {
        let mut byte = [0u8; 1];
        let read = reader.read(&mut byte).await?;
        if read == 0 {
            return if index == 0 {
                Err(FrameError::Eof)
            } else {
                Err(FrameError::Truncated)
            };
        }
        value |= u64::from(byte[0] & 0x7f) << shift;
        if byte[0] & 0x80 == 0 {
            return Ok(value);
        }
        shift += 7;
    }
    Err(FrameError::InvalidVarint)
}

#[cfg(test)]
mod tests {
    use remote_exec_proto::generated::contract::MessageKind;

    use super::{FrameError, read_frame, write_frame};

    #[tokio::test]
    async fn frames_round_trip_over_a_duplex() {
        let (mut writer, mut reader) = tokio::io::duplex(1024);
        write_frame(&mut writer, MessageKind::Hello, br#"{"broker_id":"b"}"#)
            .await
            .unwrap();
        let (kind, body) = read_frame(&mut reader).await.unwrap();
        assert_eq!(kind, MessageKind::Hello);
        assert_eq!(body, br#"{"broker_id":"b"}"#);
    }

    #[tokio::test]
    async fn clean_eof_is_distinct_from_truncation() {
        let mut reader = &b""[..];
        assert!(matches!(
            read_frame(&mut reader).await,
            Err(FrameError::Eof)
        ));

        let mut reader = &b"\x05\x01"[..];
        assert!(matches!(
            read_frame(&mut reader).await,
            Err(FrameError::Truncated)
        ));
    }
}
