//! Daemon-side exec replay log.
//!
//! The replay log covers output produced while no consumer is attached. It is
//! separate from the agent-facing transcript and is bounded by a per-session
//! window.

use std::path::{Path, PathBuf};

use tokio::io::{AsyncReadExt, AsyncSeekExt, AsyncWriteExt};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReplayGap {
    pub from_offset: u64,
    pub to_offset: u64,
    pub reason: ReplayGapReason,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReplayGapReason {
    ReplayOverflow,
}

#[derive(Debug)]
pub struct ReplayLog {
    path: PathBuf,
    file: tokio::fs::File,
    earliest_offset: u64,
    total_bytes: u64,
    window_bytes: u64,
    gaps: Vec<ReplayGap>,
}

impl ReplayLog {
    pub async fn open(
        root: &Path,
        daemon_id: &str,
        instance_id: &str,
        session_id: &str,
        window_bytes: u64,
    ) -> std::io::Result<Self> {
        let dir = root.join(daemon_id).join(instance_id).join(session_id);
        tokio::fs::create_dir_all(&dir).await?;
        let path = dir.join("output.log");
        let file = tokio::fs::OpenOptions::new()
            .create(true)
            .read(true)
            .append(true)
            .open(&path)
            .await?;
        let total_bytes = file.metadata().await?.len();
        Ok(Self {
            path,
            file,
            earliest_offset: 0,
            total_bytes,
            window_bytes,
            gaps: Vec::new(),
        })
    }

    pub fn earliest_offset(&self) -> u64 {
        self.earliest_offset
    }

    pub fn total_bytes(&self) -> u64 {
        self.total_bytes
    }

    pub fn gaps(&self) -> &[ReplayGap] {
        &self.gaps
    }

    pub async fn append(&mut self, text: &str) -> std::io::Result<()> {
        if text.is_empty() {
            return Ok(());
        }
        self.file.write_all(text.as_bytes()).await?;
        self.total_bytes += text.len() as u64;
        let window_floor = self.total_bytes.saturating_sub(self.window_bytes);
        if window_floor > self.earliest_offset {
            self.trim_to_offset(window_floor, ReplayGapReason::ReplayOverflow)
                .await?;
        }
        Ok(())
    }

    pub async fn trim_to_offset(
        &mut self,
        offset: u64,
        reason: ReplayGapReason,
    ) -> std::io::Result<()> {
        let target = offset.min(self.total_bytes);
        if target <= self.earliest_offset {
            return Ok(());
        }
        let aligned = self.utf8_boundary_at_or_before(target).await?;
        if aligned <= self.earliest_offset {
            return Ok(());
        }
        self.rewrite_suffix(aligned).await?;
        if aligned > self.earliest_offset {
            self.gaps.push(ReplayGap {
                from_offset: self.earliest_offset,
                to_offset: aligned,
                reason,
            });
        }
        self.earliest_offset = aligned;
        Ok(())
    }

    pub async fn read(&mut self, from_offset: u64, max_bytes: usize) -> std::io::Result<Vec<u8>> {
        let from = from_offset.max(self.earliest_offset).min(self.total_bytes);
        let available = (self.total_bytes - from).min(max_bytes as u64) as usize;
        self.file
            .seek(std::io::SeekFrom::Start(from - self.earliest_offset))
            .await?;
        let mut buffer = vec![0u8; available];
        self.file.read_exact(&mut buffer).await?;
        Ok(buffer)
    }

    pub async fn write_exit(&self, exit_json: &[u8]) -> std::io::Result<()> {
        let path = self.path.with_file_name("exit.json");
        tokio::fs::write(path, exit_json).await
    }

    async fn utf8_boundary_at_or_before(&mut self, offset: u64) -> std::io::Result<u64> {
        if offset >= self.total_bytes {
            return Ok(self.total_bytes);
        }
        let start = offset.saturating_sub(3).max(self.earliest_offset);
        let len = (offset - start + 1) as usize;
        self.file
            .seek(std::io::SeekFrom::Start(start - self.earliest_offset))
            .await?;
        let mut buffer = vec![0u8; len];
        self.file.read_exact(&mut buffer).await?;
        for back in 0..=3u64 {
            let candidate = offset - back;
            if candidate <= self.earliest_offset {
                break;
            }
            let index = (candidate - start) as usize;
            if index >= buffer.len() || buffer[index] & 0xC0 != 0x80 {
                return Ok(candidate);
            }
        }
        Ok(self.earliest_offset)
    }

    async fn rewrite_suffix(&mut self, from_offset: u64) -> std::io::Result<()> {
        let temp_path = self.path.with_extension("log.tmp");
        let mut temp = tokio::fs::File::create(&temp_path).await?;
        self.file
            .seek(std::io::SeekFrom::Start(from_offset - self.earliest_offset))
            .await?;
        let mut remaining = self.total_bytes - from_offset;
        let mut buffer = vec![0u8; 64 * 1024];
        while remaining > 0 {
            let chunk = remaining.min(buffer.len() as u64) as usize;
            self.file.read_exact(&mut buffer[..chunk]).await?;
            temp.write_all(&buffer[..chunk]).await?;
            remaining -= chunk as u64;
        }
        temp.flush().await?;
        temp.sync_all().await?;
        drop(temp);
        tokio::fs::rename(&temp_path, &self.path).await?;
        self.file = tokio::fs::OpenOptions::new()
            .read(true)
            .append(true)
            .open(&self.path)
            .await?;
        Ok(())
    }
}

pub async fn cleanup_other_instances(
    root: &Path,
    daemon_id: &str,
    instance_id: &str,
) -> std::io::Result<()> {
    let daemon_dir = root.join(daemon_id);
    let mut entries = match tokio::fs::read_dir(&daemon_dir).await {
        Ok(entries) => entries,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(error) => return Err(error),
    };
    while let Some(entry) = entries.next_entry().await? {
        if entry.file_name() == instance_id {
            continue;
        }
        if entry.file_type().await?.is_dir() {
            tokio::fs::remove_dir_all(entry.path()).await?;
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{ReplayGapReason, ReplayLog, cleanup_other_instances};

    #[tokio::test]
    async fn appends_and_reads_at_absolute_offsets() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::open(root.path(), "daemon", "instance", "session", 1024)
            .await
            .unwrap();
        log.append("hello").await.unwrap();
        log.append(" world").await.unwrap();
        assert_eq!(log.total_bytes(), 11);
        assert_eq!(log.read(6, 16).await.unwrap(), b"world");
    }

    #[tokio::test]
    async fn window_overflow_advances_earliest_offset_and_records_gap() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::open(root.path(), "daemon", "instance", "session", 5)
            .await
            .unwrap();
        log.append("abc").await.unwrap();
        log.append("defgh").await.unwrap();
        assert!(log.earliest_offset() > 0);
        assert!(log.total_bytes() - log.earliest_offset() <= 5);
        assert_eq!(log.gaps()[0].reason, ReplayGapReason::ReplayOverflow);
        assert_eq!(log.read(0, 64).await.unwrap(), b"defgh");
    }

    #[tokio::test]
    async fn trim_keeps_utf8_boundaries() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::open(root.path(), "daemon", "instance", "session", 1024)
            .await
            .unwrap();
        log.append("aé").await.unwrap();
        log.trim_to_offset(2, ReplayGapReason::ReplayOverflow)
            .await
            .unwrap();
        assert_eq!(log.earliest_offset(), 1);
        assert_eq!(log.read(0, 16).await.unwrap(), "é".as_bytes());
    }

    #[tokio::test]
    async fn cleanup_removes_other_instance_directories() {
        let root = tempfile::tempdir().unwrap();
        tokio::fs::create_dir_all(root.path().join("daemon/old"))
            .await
            .unwrap();
        tokio::fs::create_dir_all(root.path().join("daemon/current"))
            .await
            .unwrap();
        cleanup_other_instances(root.path(), "daemon", "current")
            .await
            .unwrap();
        assert!(!root.path().join("daemon/old").exists());
        assert!(root.path().join("daemon/current").exists());
    }
}
