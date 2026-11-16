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
    file: Option<tokio::fs::File>,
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
        super::replay_root::restrict_to_owner(&dir);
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
            file: Some(file),
            earliest_offset: 0,
            total_bytes,
            window_bytes,
            gaps: Vec::new(),
        })
    }

    /// Open a replay log without an async runtime.
    ///
    /// Session spawn happens before any output exists, so the small blocking
    /// directory and file setup is acceptable here.
    pub fn open_blocking(
        root: &Path,
        daemon_id: &str,
        instance_id: &str,
        session_id: &str,
        window_bytes: u64,
    ) -> std::io::Result<Self> {
        let dir = root.join(daemon_id).join(instance_id).join(session_id);
        std::fs::create_dir_all(&dir)?;
        super::replay_root::restrict_to_owner(&dir);
        let path = dir.join("output.log");
        let file = std::fs::OpenOptions::new()
            .create(true)
            .read(true)
            .append(true)
            .open(&path)?;
        let total_bytes = file.metadata()?.len();
        Ok(Self {
            path,
            file: Some(tokio::fs::File::from_std(file)),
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
        self.file_mut()?.write_all(text.as_bytes()).await?;
        self.total_bytes += text.len() as u64;
        let window_floor = self.total_bytes.saturating_sub(self.window_bytes);
        if window_floor > self.earliest_offset {
            self.trim_to_offset(window_floor, Some(ReplayGapReason::ReplayOverflow))
                .await?;
        }
        Ok(())
    }

    /// Drop the prefix through `offset`.
    ///
    /// A reason records the removal as a gap; `None` is an acknowledged trim
    /// where the consumer already holds the bytes.
    pub async fn trim_to_offset(
        &mut self,
        offset: u64,
        reason: Option<ReplayGapReason>,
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
        if let Some(reason) = reason {
            if aligned > self.earliest_offset {
                self.gaps.push(ReplayGap {
                    from_offset: self.earliest_offset,
                    to_offset: aligned,
                    reason,
                });
            }
        }
        self.earliest_offset = aligned;
        Ok(())
    }

    pub async fn read(&mut self, from_offset: u64, max_bytes: usize) -> std::io::Result<Vec<u8>> {
        let from = from_offset.max(self.earliest_offset).min(self.total_bytes);
        let available = (self.total_bytes - from).min(max_bytes as u64) as usize;
        let earliest = self.earliest_offset;
        let file = self.file_mut()?;
        file.seek(std::io::SeekFrom::Start(from - earliest)).await?;
        let mut buffer = vec![0u8; available];
        file.read_exact(&mut buffer).await?;
        Ok(buffer)
    }

    pub async fn write_exit(&mut self, exit_json: &[u8]) -> std::io::Result<()> {
        // A successful write_all can still own a pending Tokio blocking write.
        // Its actual outcome must precede the successful capture terminal fact.
        self.file_mut()?.flush().await?;
        let path = self.path.with_file_name("exit.json");
        tokio::fs::write(path, exit_json).await
    }

    pub fn session_dir(&self) -> &Path {
        self.path.parent().unwrap_or_else(|| Path::new("."))
    }

    fn file_mut(&mut self) -> std::io::Result<&mut tokio::fs::File> {
        self.file
            .as_mut()
            .ok_or_else(|| std::io::Error::other("replay log is closed"))
    }

    /// Release the file handle before removing the directory so Windows can
    /// delete it.
    pub async fn remove_session_dir(&mut self) -> std::io::Result<()> {
        self.file = None;
        match tokio::fs::remove_dir_all(self.session_dir()).await {
            Ok(()) => Ok(()),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(()),
            Err(error) => Err(error),
        }
    }

    async fn utf8_boundary_at_or_before(&mut self, offset: u64) -> std::io::Result<u64> {
        if offset >= self.total_bytes {
            return Ok(self.total_bytes);
        }
        let start = offset.saturating_sub(3).max(self.earliest_offset);
        let len = (offset - start + 1) as usize;
        let earliest = self.earliest_offset;
        let file = self.file_mut()?;
        file.seek(std::io::SeekFrom::Start(start - earliest))
            .await?;
        let mut buffer = vec![0u8; len];
        file.read_exact(&mut buffer).await?;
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
        let mut remaining = self.total_bytes - from_offset;
        let mut buffer = vec![0u8; 64 * 1024];
        let earliest = self.earliest_offset;
        {
            let source = self.file_mut()?;
            source
                .seek(std::io::SeekFrom::Start(from_offset - earliest))
                .await?;
            while remaining > 0 {
                let chunk = remaining.min(buffer.len() as u64) as usize;
                source.read_exact(&mut buffer[..chunk]).await?;
                temp.write_all(&buffer[..chunk]).await?;
                remaining -= chunk as u64;
            }
        }
        temp.flush().await?;
        temp.sync_all().await?;
        drop(temp);
        tokio::fs::rename(&temp_path, &self.path).await?;
        self.file = Some(
            tokio::fs::OpenOptions::new()
                .read(true)
                .append(true)
                .open(&self.path)
                .await?,
        );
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

/// Remove instance directories left behind by earlier daemon processes.
pub fn cleanup_other_instances_blocking(
    root: &Path,
    daemon_id: &str,
    instance_id: &str,
) -> std::io::Result<()> {
    let daemon_dir = root.join(daemon_id);
    let entries = match std::fs::read_dir(&daemon_dir) {
        Ok(entries) => entries,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(error) => return Err(error),
    };
    for entry in entries {
        let entry = entry?;
        if entry.file_name() == instance_id {
            continue;
        }
        if entry.file_type()?.is_dir() {
            std::fs::remove_dir_all(entry.path())?;
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{ReplayGapReason, ReplayLog, cleanup_other_instances};

    #[tokio::test]
    async fn exit_record_waits_for_the_actual_output_write_result() {
        let root = tempfile::tempdir().unwrap();
        let mut log = ReplayLog::open(root.path(), "daemon", "instance", "session", 1024)
            .await
            .unwrap();
        let output_path = log.session_dir().join("output.log");
        // Tokio accepts this small write into its buffer, but the actual OS
        // write must fail on this real read-only descriptor.
        log.file = Some(tokio::fs::File::from_std(
            std::fs::File::open(&output_path).unwrap(),
        ));
        log.append("not written").await.unwrap();
        assert!(log.write_exit(br#"{"exit_code":0}"#).await.is_err());
        assert_eq!(std::fs::metadata(&output_path).unwrap().len(), 0);
        assert!(!log.session_dir().join("exit.json").exists());
    }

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
        log.trim_to_offset(2, Some(ReplayGapReason::ReplayOverflow))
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
