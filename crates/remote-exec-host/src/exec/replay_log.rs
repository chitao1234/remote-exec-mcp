//! Daemon-side exec replay log.
//!
//! The replay log covers output produced while no consumer is attached. It is
//! separate from the agent-facing transcript and is bounded by a per-session
//! window. File storage is a private circular buffer, not a transcript file.

use std::collections::VecDeque;
use std::path::{Path, PathBuf};

use crate::error::io_context;
use tokio::io::{AsyncReadExt, AsyncSeekExt, AsyncWriteExt};
use tokio_util::bytes::Bytes;

#[derive(Debug)]
enum Storage {
    File(Option<tokio::fs::File>),
    Memory(VecDeque<MemoryBlock>),
}

#[derive(Debug)]
struct MemoryBlock {
    start: u64,
    bytes: Bytes,
}

#[derive(Debug)]
pub struct ReplayLog {
    path: Option<PathBuf>,
    removal_attempted: bool,
    storage: Storage,
    earliest_offset: u64,
    total_bytes: u64,
    window_bytes: u64,
    capacity: u64,
}

impl Drop for ReplayLog {
    fn drop(&mut self) {
        // This object only adopts an exclusively created private file. A
        // failed launch has no source registry entry to retire it later.
        if self.removal_attempted {
            return;
        }
        if let Storage::File(file) = &mut self.storage {
            file.take();
            if let Some(path) = &self.path {
                if let Err(error) = std::fs::remove_file(path) {
                    if error.kind() != std::io::ErrorKind::NotFound {
                        tracing::warn!(path = %path.display(), %error, "failed to remove released exec replay file");
                    }
                }
            }
        }
    }
}

/// One immutable replay range. The offset is selected while holding the replay
/// owner, so a waiting reader cannot label newer, trimmed data with an old cursor.
#[derive(Debug)]
pub struct ReplayRead {
    pub from_offset: u64,
    pub text: String,
}

impl ReplayLog {
    pub async fn create(path: &Path, window_bytes: u64) -> std::io::Result<Self> {
        let capacity = Self::capacity(window_bytes)?;
        let file = tokio::fs::OpenOptions::new()
            .create_new(true)
            .read(true)
            .write(true)
            .open(path)
            .await
            .map_err(|error| {
                io_context(error, format!("creating exec replay `{}`", path.display()))
            })?;
        Ok(Self::from_file(path, file, window_bytes, capacity))
    }

    /// Small file creation happens before source output starts. Existing files
    /// are never truncated or adopted as a new capture.
    pub fn create_blocking(path: &Path, window_bytes: u64) -> std::io::Result<Self> {
        let capacity = Self::capacity(window_bytes)?;
        let file = std::fs::OpenOptions::new()
            .create_new(true)
            .read(true)
            .write(true)
            .open(path)
            .map_err(|error| {
                io_context(error, format!("creating exec replay `{}`", path.display()))
            })?;
        Ok(Self::from_file(
            path,
            tokio::fs::File::from_std(file),
            window_bytes,
            capacity,
        ))
    }

    fn capacity(window_bytes: u64) -> std::io::Result<u64> {
        if window_bytes == 0 {
            return Err(std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "replay window must be positive",
            ));
        }
        window_bytes.checked_add(3).ok_or_else(|| {
            std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "replay window is too large",
            )
        })
    }

    fn from_file(path: &Path, file: tokio::fs::File, window_bytes: u64, capacity: u64) -> Self {
        Self {
            path: Some(path.to_path_buf()),
            removal_attempted: false,
            storage: Storage::File(Some(file)),
            earliest_offset: 0,
            total_bytes: 0,
            window_bytes,
            capacity,
        }
    }

    pub(crate) fn create_memory(window_bytes: u64) -> std::io::Result<Self> {
        let capacity = Self::capacity(window_bytes)?;
        Ok(Self {
            path: None,
            removal_attempted: false,
            storage: Storage::Memory(VecDeque::new()),
            earliest_offset: 0,
            total_bytes: 0,
            window_bytes,
            capacity,
        })
    }

    pub fn earliest_offset(&self) -> u64 {
        self.earliest_offset
    }

    pub fn total_bytes(&self) -> u64 {
        self.total_bytes
    }

    pub async fn append(&mut self, text: &str) -> std::io::Result<()> {
        self.append_owned(text.to_owned()).await
    }

    pub async fn append_owned(&mut self, text: String) -> std::io::Result<()> {
        let before = self.total_bytes;
        let result = if matches!(&self.storage, Storage::Memory(_)) {
            self.append_memory(text).await
        } else {
            self.append_file(&text).await
        };
        if result.is_err() {
            // A partial circular write may have overwritten retained bytes.
            // Close the failed resource so no reader can expose stale offsets
            // as valid output; the source owner publishes the capture failure.
            if let Storage::File(file) = &mut self.storage {
                file.take();
            }
            self.total_bytes = before;
        }
        result
    }

    async fn append_memory(&mut self, text: String) -> std::io::Result<()> {
        if text.is_empty() {
            return Ok(());
        }
        let before = self.total_bytes;
        let end = before
            .checked_add(text.len() as u64)
            .ok_or_else(|| std::io::Error::other("exec replay output offset overflow"))?;
        let skipped = text
            .len()
            .saturating_sub(self.capacity.min(usize::MAX as u64) as usize);
        let start = before + skipped as u64;
        let bytes = if skipped == 0 {
            Bytes::from(text.into_bytes())
        } else {
            Bytes::copy_from_slice(&text.as_bytes()[skipped..])
        };
        match &mut self.storage {
            Storage::Memory(blocks) => blocks.push_back(MemoryBlock { start, bytes }),
            Storage::File(_) => unreachable!("memory append on file replay"),
        }
        self.total_bytes = end;
        let window_floor = end.saturating_sub(self.window_bytes);
        if window_floor > self.earliest_offset {
            self.trim_to_offset(window_floor).await?;
        }
        Ok(())
    }

    async fn append_file(&mut self, text: &str) -> std::io::Result<()> {
        if text.is_empty() {
            return Ok(());
        }
        let end = self
            .total_bytes
            .checked_add(text.len() as u64)
            .ok_or_else(|| std::io::Error::other("exec replay output offset overflow"))?;
        // The replay file is private and is not reopened across daemon restarts.
        // Circular addressing removes all prefix-copying from ACK and overflow.
        // Three extra bytes preserve the preceding UTF-8 boundary at overflow.
        // A single incoming batch may itself exceed the whole window. Only
        // its newest capacity bytes can survive, so do not write the discarded
        // prefix or turn a tiny configured window into thousands of seeks.
        let skipped = text
            .len()
            .saturating_sub(self.capacity.min(usize::MAX as u64) as usize);
        let path = self.path.clone().expect("file replay path");
        let mut position = self.total_bytes + skipped as u64;
        let mut remaining = &text.as_bytes()[skipped..];
        while !remaining.is_empty() {
            let physical = position % self.capacity;
            let count = (remaining.len() as u64).min(self.capacity - physical) as usize;
            let file = self.file_mut()?;
            file.seek(std::io::SeekFrom::Start(physical))
                .await
                .map_err(|error| {
                    io_context(
                        error,
                        format!("seeking exec replay `{}` to {physical}", path.display()),
                    )
                })?;
            file.write_all(&remaining[..count]).await.map_err(|error| {
                io_context(
                    error,
                    format!("writing exec replay `{}` at {physical}", path.display()),
                )
            })?;
            position += count as u64;
            remaining = &remaining[count..];
        }
        self.total_bytes = end;
        let window_floor = self.total_bytes.saturating_sub(self.window_bytes);
        if window_floor > self.earliest_offset {
            self.trim_to_offset(window_floor).await?;
        }
        Ok(())
    }

    /// Drop the prefix through `offset`.
    pub async fn trim_to_offset(&mut self, offset: u64) -> std::io::Result<()> {
        let target = offset.min(self.total_bytes);
        if target <= self.earliest_offset {
            return Ok(());
        }
        let aligned = self.utf8_boundary_at_or_before(target).await?;
        if aligned <= self.earliest_offset {
            return Ok(());
        }
        if let Storage::Memory(blocks) = &mut self.storage {
            while blocks
                .front()
                .is_some_and(|block| block.start + block.bytes.len() as u64 <= aligned)
            {
                blocks.pop_front();
            }
            if let Some(front) = blocks.front_mut() {
                if aligned > front.start {
                    front.bytes = front.bytes.slice((aligned - front.start) as usize..);
                    front.start = aligned;
                }
            }
        }
        self.earliest_offset = aligned;
        Ok(())
    }

    /// Read complete characters up to the requested chunk size. A chunk smaller
    /// than its first character returns that one character to guarantee progress.
    pub async fn read(
        &mut self,
        from_offset: u64,
        max_bytes: usize,
    ) -> std::io::Result<ReplayRead> {
        let from = from_offset.max(self.earliest_offset).min(self.total_bytes);
        let available = if max_bytes == 0 {
            0
        } else {
            (self.total_bytes - from).min(max_bytes.saturating_add(3) as u64) as usize
        };
        let mut buffer = Vec::with_capacity(available);
        match &mut self.storage {
            Storage::Memory(blocks) => {
                buffer.resize(available, 0);
                Self::read_memory_at(blocks, from, &mut buffer)?;
            }
            Storage::File(file) => {
                while buffer.len() < available {
                    let physical = (from + buffer.len() as u64) % self.capacity;
                    let count = ((available - buffer.len()) as u64).min(self.capacity - physical);
                    let file = file
                        .as_mut()
                        .ok_or_else(|| std::io::Error::other("replay log is closed"))?;
                    file.seek(std::io::SeekFrom::Start(physical))
                        .await
                        .map_err(|error| {
                            io_context(
                                error,
                                format!(
                                    "seeking exec replay `{}` to {physical}",
                                    self.path.as_ref().expect("file replay path").display()
                                ),
                            )
                        })?;
                    let mut segment = file.take(count);
                    while segment.limit() > 0 {
                        if segment.read_buf(&mut buffer).await.map_err(|error| {
                            io_context(
                                error,
                                format!(
                                    "reading exec replay `{}` from {from}",
                                    self.path.as_ref().expect("file replay path").display()
                                ),
                            )
                        })? == 0
                        {
                            return Err(io_context(
                                std::io::ErrorKind::UnexpectedEof.into(),
                                format!(
                                    "reading exec replay `{}` from {from}",
                                    self.path.as_ref().expect("file replay path").display()
                                ),
                            ));
                        }
                    }
                }
            }
        }
        let mut end = max_bytes.min(buffer.len());
        while end > 0 && end < buffer.len() && buffer[end] & 0xC0 == 0x80 {
            end -= 1;
        }
        if end == 0 && max_bytes > 0 && !buffer.is_empty() {
            end = 1;
            while end < buffer.len() && buffer[end] & 0xC0 == 0x80 {
                end += 1;
            }
        }
        buffer.truncate(end);
        // Converting the owned allocation validates once without copying it.
        // Incomplete text at the physical end is corruption, not a chunk split.
        let text = String::from_utf8(buffer)
            .map_err(|error| std::io::Error::new(std::io::ErrorKind::InvalidData, error))?;
        Ok(ReplayRead {
            from_offset: from,
            text,
        })
    }

    pub async fn finish_capture(&mut self) -> std::io::Result<()> {
        // Observe the actual write result before publishing successful capture.
        // Replay has no restart reader; a shadow terminal file adds no recovery.
        match &mut self.storage {
            Storage::File(file) => file
                .as_mut()
                .ok_or_else(|| std::io::Error::other("replay log is closed"))?
                .flush()
                .await
                .map_err(|error| {
                    io_context(
                        error,
                        format!(
                            "flushing exec replay `{}`",
                            self.path.as_ref().expect("file replay path").display()
                        ),
                    )
                }),
            Storage::Memory(_) => Ok(()),
        }
    }

    pub fn path(&self) -> Option<&Path> {
        self.path.as_deref()
    }

    fn file_mut(&mut self) -> std::io::Result<&mut tokio::fs::File> {
        match &mut self.storage {
            Storage::File(file) => file
                .as_mut()
                .ok_or_else(|| std::io::Error::other("replay log is closed")),
            Storage::Memory(_) => Err(std::io::Error::other("replay log is in memory")),
        }
    }

    /// Release the file handle before deleting only this capture's file. Other
    /// captures share its run directory and retain their own cleanup owners.
    pub async fn remove_file(&mut self) -> std::io::Result<()> {
        if std::mem::replace(&mut self.removal_attempted, true) {
            return Ok(());
        }
        let Some(path) = self.path.as_ref() else {
            if let Storage::Memory(blocks) = &mut self.storage {
                blocks.clear();
            }
            self.earliest_offset = self.total_bytes;
            return Ok(());
        };
        if let Storage::File(file) = &mut self.storage {
            *file = None;
        }
        match tokio::fs::remove_file(path).await {
            Ok(()) => Ok(()),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
            Err(error) => Err(io_context(
                error,
                format!("removing exec replay `{}`", path.display()),
            )),
        }
    }

    async fn utf8_boundary_at_or_before(&mut self, offset: u64) -> std::io::Result<u64> {
        if offset >= self.total_bytes {
            return Ok(self.total_bytes);
        }
        let start = offset.saturating_sub(3).max(self.earliest_offset);
        let len = (offset - start + 1) as usize;
        let mut buffer = [0u8; 4];
        self.read_at(start, &mut buffer[..len]).await?;
        for back in 0..=3u64 {
            let candidate = offset - back;
            if candidate <= self.earliest_offset {
                break;
            }
            let index = (candidate - start) as usize;
            if index >= len || buffer[index] & 0xC0 != 0x80 {
                return Ok(candidate);
            }
        }
        Ok(self.earliest_offset)
    }

    async fn read_at(&mut self, offset: u64, bytes: &mut [u8]) -> std::io::Result<()> {
        match &mut self.storage {
            Storage::Memory(blocks) => Self::read_memory_at(blocks, offset, bytes),
            Storage::File(file) => {
                let mut offset = offset;
                let mut bytes = bytes;
                while !bytes.is_empty() {
                    let physical = offset % self.capacity;
                    let count = (bytes.len() as u64).min(self.capacity - physical) as usize;
                    let file = file
                        .as_mut()
                        .ok_or_else(|| std::io::Error::other("replay log is closed"))?;
                    file.seek(std::io::SeekFrom::Start(physical))
                        .await
                        .map_err(|error| {
                            io_context(
                                error,
                                format!(
                                    "seeking exec replay `{}` to {physical}",
                                    self.path.as_ref().expect("file replay path").display()
                                ),
                            )
                        })?;
                    file.read_exact(&mut bytes[..count])
                        .await
                        .map_err(|error| {
                            io_context(
                                error,
                                format!(
                                    "reading exec replay `{}` at {physical}",
                                    self.path.as_ref().expect("file replay path").display()
                                ),
                            )
                        })?;
                    offset += count as u64;
                    bytes = &mut bytes[count..];
                }
                Ok(())
            }
        }
    }

    fn read_memory_at(
        blocks: &VecDeque<MemoryBlock>,
        mut offset: u64,
        mut output: &mut [u8],
    ) -> std::io::Result<()> {
        for block in blocks {
            let end = block.start + block.bytes.len() as u64;
            if offset >= end {
                continue;
            }
            if offset < block.start {
                return Err(std::io::ErrorKind::UnexpectedEof.into());
            }
            let skip = (offset - block.start) as usize;
            let count = output.len().min(block.bytes.len() - skip);
            output[..count].copy_from_slice(&block.bytes[skip..skip + count]);
            offset += count as u64;
            output = &mut output[count..];
            if output.is_empty() {
                return Ok(());
            }
        }
        if output.is_empty() {
            Ok(())
        } else {
            Err(std::io::ErrorKind::UnexpectedEof.into())
        }
    }
}

#[cfg(test)]
mod tests {
    use tokio::io::{AsyncSeekExt, AsyncWriteExt};

    use super::{ReplayLog, Storage};

    #[test]
    fn releasing_a_capture_without_a_registry_entry_removes_its_file() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("00000000.bin");
        let log = ReplayLog::create_blocking(&path, 1024).unwrap();
        assert!(path.exists());
        drop(log);
        assert!(!path.exists());
        assert!(ReplayLog::create_blocking(&path, 0).is_err());
        assert!(!path.exists());
    }

    #[tokio::test]
    async fn capture_completion_waits_for_the_actual_output_write_result() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 1024)
            .await
            .unwrap();
        let output_path = log.path().unwrap().to_path_buf();
        // Tokio accepts this small write into its buffer, but the actual OS
        // write must fail on this real read-only descriptor.
        log.storage = Storage::File(Some(tokio::fs::File::from_std(
            std::fs::File::open(&output_path).unwrap(),
        )));
        log.append("not written").await.unwrap();
        assert!(log.finish_capture().await.is_err());
        assert_eq!(std::fs::metadata(&output_path).unwrap().len(), 0);
        assert!(!log.path().unwrap().with_extension("json").exists());
    }

    #[tokio::test]
    async fn appends_and_reads_at_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 1024)
            .await
            .unwrap();
        log.append("hello").await.unwrap();
        log.append(" world").await.unwrap();
        assert_eq!(log.total_bytes(), 11);
        assert_eq!(log.read(6, 16).await.unwrap().text.as_bytes(), b"world");
    }

    #[tokio::test]
    async fn memory_replay_uses_absolute_offsets_and_never_creates_a_file() {
        let mut log = ReplayLog::create_memory(8).unwrap();
        log.append_owned("aé🙂z".to_string()).await.unwrap();
        assert!(log.path().is_none());
        assert_eq!(log.read(0, 64).await.unwrap().text, "aé🙂z");
        log.trim_to_offset(3).await.unwrap();
        assert_eq!(log.earliest_offset(), 3);
        log.append_owned("tail".to_string()).await.unwrap();
        let read = log.read(0, 64).await.unwrap();
        assert_eq!(read.from_offset, log.earliest_offset());
        assert_eq!(read.text, "🙂ztail");
        log.finish_capture().await.unwrap();
        log.remove_file().await.unwrap();
        assert_eq!(log.total_bytes(), 12);
        assert_eq!(log.read(0, 64).await.unwrap().text, "");
    }

    #[tokio::test]
    async fn memory_replay_keeps_only_a_utf8_aligned_window_after_large_chunks() {
        let mut log = ReplayLog::create_memory(8).unwrap();
        let text = format!("{}tailé🙂", "x".repeat(1024));
        log.append_owned(text.clone()).await.unwrap();
        let read = log.read(0, 64).await.unwrap();
        assert_eq!(read.from_offset, log.earliest_offset());
        assert!(text.is_char_boundary(read.from_offset as usize));
        assert_eq!(read.text, text[read.from_offset as usize..]);
        assert!(log.total_bytes() - log.earliest_offset() <= 11);
    }

    #[tokio::test]
    async fn window_overflow_advances_earliest_offset() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 5)
            .await
            .unwrap();
        log.append("abc").await.unwrap();
        log.append("defgh").await.unwrap();
        assert!(log.earliest_offset() > 0);
        assert!(log.total_bytes() - log.earliest_offset() <= 5);
        let read = log.read(0, 64).await.unwrap();
        assert_eq!(read.from_offset, 3);
        assert_eq!(read.text, "defgh");
    }

    #[tokio::test]
    async fn chunk_limits_preserve_characters_and_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 512 * 1024)
            .await
            .unwrap();
        let text = "aé🙂中tail";
        log.append(text).await.unwrap();
        for limit in [1, 2, 3, 4, 5, 64 * 1024, 256 * 1024] {
            let mut offset = 0;
            let mut received = String::new();
            while offset < text.len() as u64 {
                let read = log.read(offset, limit).await.unwrap();
                assert_eq!(read.from_offset, offset);
                assert!(!read.text.is_empty());
                assert!(read.text.len() <= limit.max(4));
                offset += read.text.len() as u64;
                received.push_str(&read.text);
            }
            assert_eq!(received, text);
        }
        for limit in [64 * 1024, 256 * 1024] {
            let prefix = log.total_bytes();
            let text = format!("{}é🙂中tail", "x".repeat(limit - 1));
            log.append(&text).await.unwrap();
            let first = log.read(prefix, limit).await.unwrap();
            assert_eq!(first.from_offset, prefix);
            assert_eq!(first.text.len(), limit - 1);
            let second = log
                .read(prefix + first.text.len() as u64, limit)
                .await
                .unwrap();
            assert_eq!(second.from_offset, prefix + first.text.len() as u64);
            assert_eq!(second.text, "é🙂中tail");
        }
    }

    #[tokio::test]
    async fn invalid_text_after_a_valid_prefix_is_a_read_error() {
        let root = tempfile::tempdir().unwrap();
        for (id, damaged) in [
            ("interior", b"valid\xfftail".as_slice()),
            ("end", b"valid\xe2"),
        ] {
            let mut log = ReplayLog::create(&root.path().join(format!("{id}.bin")), 1024)
                .await
                .unwrap();
            log.append(&"x".repeat(damaged.len())).await.unwrap();
            let file = log.file_mut().unwrap();
            file.seek(std::io::SeekFrom::Start(0)).await.unwrap();
            file.write_all(damaged).await.unwrap();
            let error = log.read(0, 64).await.unwrap_err();
            assert_eq!(error.kind(), std::io::ErrorKind::InvalidData);
        }
    }

    #[tokio::test]
    async fn trim_keeps_utf8_boundaries() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 1024)
            .await
            .unwrap();
        log.append("aé").await.unwrap();
        log.trim_to_offset(2).await.unwrap();
        assert_eq!(log.earliest_offset(), 1);
        assert_eq!(
            log.read(0, 16).await.unwrap().text.as_bytes(),
            "é".as_bytes()
        );
    }

    #[tokio::test]
    async fn a_failed_circular_write_cannot_be_read_as_valid_retained_output() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 4)
            .await
            .unwrap();
        log.append("abcd").await.unwrap();
        assert_eq!(log.read(0, 4).await.unwrap().text.as_bytes(), b"abcd");
        log.storage = Storage::File(Some(tokio::fs::File::from_std(
            std::fs::File::open(log.path().unwrap()).unwrap(),
        )));
        // Overflow observes the deferred write result while finding the new
        // UTF-8 head. The failed ring must not serve its old logical range.
        assert!(log.append("efgh").await.is_err());
        assert!(log.read(0, 4).await.is_err());
        assert!(log.append("later").await.is_err());
        log.remove_file().await.unwrap();
        assert!(!log.path().unwrap().exists());
    }

    #[tokio::test]
    async fn circular_replay_retains_wrapped_utf8_without_rewriting_acknowledged_bytes() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 17)
            .await
            .unwrap();
        // Force short reads, including inside four-byte UTF-8 characters and
        // across the physical ring boundary.
        log.file_mut().unwrap().set_max_buf_size(3);
        let mut produced = String::new();
        for index in 0..100 {
            let text = format!("{index}é🙂");
            produced.push_str(&text);
            log.append(&text).await.unwrap();
            let start = log.earliest_offset() as usize;
            assert!(produced.is_char_boundary(start));
            assert_eq!(
                log.read(0, usize::MAX).await.unwrap().text.as_bytes(),
                &produced.as_bytes()[start..]
            );
            assert!(log.total_bytes() - log.earliest_offset() <= 20);
        }
        let path = log.path().unwrap().to_path_buf();
        let before = tokio::fs::read(&path).await.unwrap();
        assert!(before.len() <= 20);
        #[cfg(unix)]
        let inode = {
            use std::os::unix::fs::MetadataExt;
            tokio::fs::metadata(&path).await.unwrap().ino()
        };
        log.trim_to_offset(log.total_bytes()).await.unwrap();
        assert!(log.read(0, 100).await.unwrap().text.is_empty());
        assert_eq!(tokio::fs::read(&path).await.unwrap(), before);
        #[cfg(unix)]
        {
            use std::os::unix::fs::MetadataExt;
            assert_eq!(tokio::fs::metadata(&path).await.unwrap().ino(), inode);
        }
        assert!(!path.with_extension("log.tmp").exists());
        log.append("after-ack").await.unwrap();
        assert_eq!(
            log.read(produced.len() as u64, 100)
                .await
                .unwrap()
                .text
                .as_bytes(),
            b"after-ack"
        );
    }

    #[tokio::test]
    async fn tiny_windows_and_large_unicode_batches_keep_complete_characters() {
        let root = tempfile::tempdir().unwrap();
        let text = "aé🙂".repeat(100);
        for window in 1..16 {
            let mut log = ReplayLog::create(&root.path().join(format!("{window:08x}.bin")), window)
                .await
                .unwrap();
            log.append(&text).await.unwrap();
            let start = log.earliest_offset() as usize;
            assert!(text.is_char_boundary(start));
            assert_eq!(
                log.read(0, 100).await.unwrap().text.as_bytes(),
                &text.as_bytes()[start..]
            );
            assert!(log.total_bytes() - log.earliest_offset() <= window + 3);
        }
    }

    #[tokio::test]
    async fn a_large_append_writes_only_the_retained_tail() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::create(&root.path().join("00000000.bin"), 8)
            .await
            .unwrap();
        for _ in 0..100 {
            log.append(&"x".repeat(65_536)).await.unwrap();
            assert_eq!(log.read(0, 100).await.unwrap().text.as_bytes(), b"xxxxxxxx");
            log.trim_to_offset(log.total_bytes()).await.unwrap();
        }
        assert!(
            tokio::fs::metadata(log.path().unwrap())
                .await
                .unwrap()
                .len()
                <= 11
        );
    }

    #[tokio::test]
    async fn creating_a_second_capture_never_truncates_an_existing_file() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("00000000.bin");
        let mut log = ReplayLog::create(&path, 1024).await.unwrap();
        log.append("kept").await.unwrap();
        assert_eq!(
            ReplayLog::create(&path, 1024).await.unwrap_err().kind(),
            std::io::ErrorKind::AlreadyExists
        );
        assert_eq!(log.read(0, 100).await.unwrap().text, "kept");
    }
}
