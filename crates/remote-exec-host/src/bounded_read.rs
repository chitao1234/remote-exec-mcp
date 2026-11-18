use tokio::io::{AsyncRead, AsyncReadExt};

/// Read at most this many bytes, without waiting for EOF once the budget is
/// consumed. Callers can allow one extra byte to distinguish an exact fit from
/// an oversized input before decoding it.
pub(crate) async fn read_up_to(
    reader: &mut (impl AsyncRead + Unpin),
    max_bytes: u64,
) -> std::io::Result<Vec<u8>> {
    let mut bytes = Vec::new();
    reader.take(max_bytes).read_to_end(&mut bytes).await?;
    Ok(bytes)
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    #[tokio::test]
    async fn budget_stops_before_eof_and_leaves_the_suffix_unread() {
        let (mut producer, mut reader) = tokio::io::duplex(16);
        producer.write_all(b"abcdefgh").await.unwrap();
        let bytes = tokio::time::timeout(Duration::from_secs(2), super::read_up_to(&mut reader, 5))
            .await
            .expect("the read budget must not wait for the open producer")
            .unwrap();
        assert_eq!(bytes, b"abcde");
        let mut suffix = [0u8; 3];
        reader.read_exact(&mut suffix).await.unwrap();
        assert_eq!(&suffix, b"fgh");
    }
}
