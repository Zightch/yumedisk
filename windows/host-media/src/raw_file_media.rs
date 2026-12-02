use std::fs::File;
use std::fs::OpenOptions;
use std::io;
use std::os::windows::fs::FileExt;
use std::path::Path;
use std::sync::Mutex;
use std::sync::RwLock;

use backend_rust::BackendError;
use backend_rust::Media;

use crate::file_mapping::FileMapping;
use crate::media_bounds::align_up_capacity_bytes;
use crate::media_bounds::validate_range;
use crate::media_bounds::visible_backed_length;


#[derive(Debug)]
pub enum RawFileMediaError {
    OpenFailed {
        read_write: io::Error,
        read_only: io::Error,
    },
    MetadataFailed(io::Error),
    NoUsableCapacity {
        actual_size_bytes: u64,
    },
}

pub struct RawFileMedia {
    file: Mutex<File>,
    /// Serializes the copies that go through the mapped view: `read_locked`
    /// takes this shared and `write_locked` takes it exclusively. The raw
    /// addresses returned by `source_ptr` / `target_ptr` are used after this
    /// lock is released; their exclusion comes from the AppKernel lease
    /// counters (`media_readers` / `direct_writes`), not from this lock.
    mapping_lock: RwLock<()>,
    /// File-backed section shared with the miniport for page-direct delivery.
    /// `None` keeps the media on the locked copy path (for example when the
    /// file length is not sector-aligned, the section cannot be created, or
    /// the media is read-only). Read-only media never map: they hand out no
    /// section and no direct read pointer (see `source_ptr`).
    mapping: Option<FileMapping>,
    actual_size_bytes: u64,
    size_bytes: u64,
    read_only: bool,
}

impl RawFileMedia {
    pub fn open(
        path: &Path,
        force_read_only: bool,
        sector_size_bytes: u32,
    ) -> Result<Self, RawFileMediaError> {
        let (file, source_read_only) = match OpenOptions::new().read(true).write(true).open(path) {
            Ok(file) => (file, false),
            Err(read_write_error) => match OpenOptions::new().read(true).open(path) {
                Ok(file) => (file, true),
                Err(read_only_error) => {
                    return Err(RawFileMediaError::OpenFailed {
                        read_write: read_write_error,
                        read_only: read_only_error,
                    });
                }
            },
        };

        let actual_size_bytes = file
            .metadata()
            .map_err(RawFileMediaError::MetadataFailed)?
            .len();
        if actual_size_bytes == 0 {
            return Err(RawFileMediaError::NoUsableCapacity { actual_size_bytes });
        }

        let alignment_bytes = u64::from(sector_size_bytes);
        let size_bytes =
            align_up_capacity_bytes(actual_size_bytes, alignment_bytes).ok_or_else(|| {
                RawFileMediaError::MetadataFailed(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "raw file aligned capacity overflow",
                ))
            })?;

        let read_only = force_read_only || source_read_only;
        /* A file-backed section lets the miniport serve write SRBs straight
        from the same pages. Only map when the file already covers the aligned
        capacity; otherwise keep the zero-fill tail semantics on the locked
        path. Read-only media deliberately never map: they deliver no section,
        and their reads must not expose a mapping address to the driver's ACK
        path (the driver copies it with `RtlCopyMemory`, without an MDL or
        exception handling, so a cold page whose backing read fails could not
        be confined to the current SRB). Read-only reads use the file handle,
        which reports I/O errors. Failure to create the section is not fatal:
        the disk still works through read_locked/write_locked. */
        let mapping = if !read_only && actual_size_bytes == size_bytes {
            FileMapping::new(&file, size_bytes, true).ok()
        } else {
            None
        };

        Ok(Self {
            file: Mutex::new(file),
            mapping_lock: RwLock::new(()),
            mapping,
            actual_size_bytes,
            size_bytes,
            read_only,
        })
    }

    pub fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    pub fn read_only(&self) -> bool {
        self.read_only
    }
}

impl Media for RawFileMedia {
    fn size_bytes(&self) -> u64 {
        self.size_bytes
    }

    fn read_locked(&self, offset: u64, buffer: &mut [u8]) -> Result<(), BackendError> {
        if buffer.is_empty() {
            return Ok(());
        }
        validate_range(self.size_bytes, offset, buffer.len())?;

        let file_backed_length =
            visible_backed_length(self.actual_size_bytes, offset, buffer.len())
                .ok_or(BackendError::InvalidParameter)?;
        if file_backed_length == 0 {
            buffer.fill(0);
            return Ok(());
        }

        if let Some(mapping) = &self.mapping {
            let begin = usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)?;
            /* A read copy shares the view with concurrent read copies;
            `write_locked` takes the same lock exclusively. */
            let _guard = self
                .mapping_lock
                .read()
                .expect("raw file media mapping lock should not be poisoned");
            unsafe {
                std::ptr::copy_nonoverlapping(
                    mapping.as_ptr().add(begin),
                    buffer.as_mut_ptr(),
                    buffer.len(),
                );
            }
            return Ok(());
        }

        let file = self
            .file
            .lock()
            .expect("raw file media mutex should not be poisoned");
        let (file_backed_buffer, zero_fill_buffer) = buffer.split_at_mut(file_backed_length);
        read_all_at(&file, offset, file_backed_buffer)
            .map_err(|_| BackendError::InvalidParameter)?;
        zero_fill_buffer.fill(0);
        Ok(())
    }

    fn write_locked(&self, offset: u64, data: &[u8]) -> Result<(), BackendError> {
        if data.is_empty() {
            return Ok(());
        }
        validate_range(self.size_bytes, offset, data.len())?;

        if self.read_only {
            return Err(BackendError::InvalidParameter);
        }

        let file_backed_length = visible_backed_length(self.actual_size_bytes, offset, data.len())
            .ok_or(BackendError::InvalidParameter)?;
        if file_backed_length == 0 {
            return Ok(());
        }

        if let Some(mapping) = &self.mapping {
            let begin = usize::try_from(offset).map_err(|_| BackendError::InvalidParameter)?;
            /* A write copy must not interleave with another mapped copy in
            either direction; the driver's direct write target copies happen
            under a write lease and are not covered by this lock. */
            let _guard = self
                .mapping_lock
                .write()
                .expect("raw file media mapping lock should not be poisoned");
            unsafe {
                std::ptr::copy_nonoverlapping(
                    data.as_ptr(),
                    mapping.as_ptr().add(begin),
                    file_backed_length,
                );
            }
            return Ok(());
        }

        let file = self
            .file
            .lock()
            .expect("raw file media mutex should not be poisoned");
        write_all_at(&file, offset, &data[..file_backed_length])
            .map_err(|_| BackendError::InvalidParameter)
    }

    fn source_ptr(&self, offset: u64, length: usize) -> Option<*const u8> {
        /* 只读盘绝不把映射页的裸地址交给驱动。驱动结算 ack 时直接
           `RtlCopyMemory`，没有按 SRB 锁页，也没有异常处理；文件页在
           内核拷贝里做调入时若底层 I/O 失败，异常既不能归属到这一笔
           SRB，也不能安全恢复。返回 `None` 会让 `host_read_source`
           回 `AK_STATUS_NOT_SUPPORTED`，AppKernel 于是回退到
           `read_bytes` → `read_locked`：拷贝在宿主进程里完成，读走
           文件句柄，I/O 错误可以作为该 SRB 的失败状态返回。只读盘
           因此在 `open` 里也不再建映射。 */
        if self.read_only {
            return None;
        }
        let mapping = self.mapping.as_ref()?;
        let begin = usize::try_from(offset).ok()?;
        validate_range(self.size_bytes, offset, length).ok()?;
        Some(unsafe { mapping.as_ptr().add(begin) })
    }

    fn target_ptr(&self, offset: u64, length: usize) -> Option<*mut u8> {
        if self.read_only {
            return None;
        }
        let mapping = self.mapping.as_ref()?;
        let begin = usize::try_from(offset).ok()?;
        validate_range(self.size_bytes, offset, length).ok()?;
        Some(unsafe { mapping.as_ptr().add(begin) })
    }

    fn media_section_handle(&self) -> Option<u64> {
        /* 只读盘不把 section 交给微端口：它没有可写路径，读走
           READ_BATCH 的复制路径（`source_ptr` 对只读返回 `None`），
           少一条跨进程映射。可写文件共享 section，由该盘
           PASSIVE_LEVEL media worker 按 SRB 锁页拷贝。 */
        if self.read_only {
            return None;
        }
        self.mapping.as_ref().map(FileMapping::handle)
    }

    fn adopt_pending(&self, writes: Vec<(u64, Vec<u8>)>) -> Result<usize, BackendError> {
        let count = writes.len();
        for (offset, data) in writes {
            self.write_locked(offset, &data)?;
        }
        /* `write_locked` 在映射路径上只把字节写进映射页，页回写要到这里的
        flush 才发生。写回失败必须向上传播，否则宿主会对驱动回成功的
        AdoptStagingAck、系统完成弹出，而数据并没有落盘。`BackendError`
        没有携带 io 错误的 variant，这里沿用本 crate 把底层 I/O 失败映射为
        `InvalidParameter` 的既有约定。 */
        self.flush()
            .map_err(|_| BackendError::InvalidParameter)?;
        Ok(count)
    }
}

impl RawFileMedia {
    /// 把映射页和文件刷到磁盘，错误交给调用方决定怎么处理。映射刷写和
    /// `sync_all` 都执行，用 `and` 保留第一个错误。
    fn flush(&self) -> io::Result<()> {
        /* 只读媒体没有任何写入路径（`write_locked` 拒绝写、`target_ptr` 返回
           `None`），而 `FlushFileBuffers` 需要句柄带写权限；只读盘在弹出时
           不能凭空报写回失败。 */
        if self.read_only {
            return Ok(());
        }
        /* 未按扇区对齐的文件不建 mapping，`write_locked` 直接走文件句柄写；
           这些写同样停在文件缓存里，必须 `sync_all` 才算落盘。映射页写回
           只在有 mapping 时才需要。 */
        let view_result = match &self.mapping {
            Some(mapping) => mapping.flush(),
            None => Ok(()),
        };
        let sync_result = match self.file.lock() {
            Ok(file) => file.sync_all(),
            Err(_) => Err(io::Error::new(
                io::ErrorKind::Other,
                "raw file media mutex poisoned",
            )),
        };
        view_result.and(sync_result)
    }
}

impl Drop for RawFileMedia {
    fn drop(&mut self) {
        /* `Drop` 无法返回错误：这里允许吞掉，但保留最后一次写回尝试。 */
        let _ = self.flush();
    }
}

fn read_all_at(file: &File, mut offset: u64, mut buffer: &mut [u8]) -> io::Result<()> {
    while !buffer.is_empty() {
        let bytes_read = file.seek_read(buffer, offset)?;
        if bytes_read == 0 {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "raw file read reached eof",
            ));
        }

        let (_, remaining) = buffer.split_at_mut(bytes_read);
        buffer = remaining;
        offset += bytes_read as u64;
    }

    Ok(())
}

fn write_all_at(file: &File, mut offset: u64, mut data: &[u8]) -> io::Result<()> {
    while !data.is_empty() {
        let bytes_written = file.seek_write(data, offset)?;
        if bytes_written == 0 {
            return Err(io::Error::new(
                io::ErrorKind::WriteZero,
                "raw file write returned zero bytes",
            ));
        }

        data = &data[bytes_written..];
        offset += bytes_written as u64;
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::RawFileMedia;
    use super::RawFileMediaError;
    use backend_rust::BackendError;
    use backend_rust::Media;
    use std::fs;
    use std::fs::OpenOptions;
    use std::io::Write;
    use std::path::PathBuf;
    use std::sync::mpsc::RecvTimeoutError;
    use std::time::Duration;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    fn temp_file_path(name: &str) -> PathBuf {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system clock before epoch")
            .as_nanos();
        std::env::temp_dir().join(format!("{}_{}_raw.bin", name, unique))
    }

    fn create_raw_file(name: &str, len: usize, fill: u8) -> PathBuf {
        let path = temp_file_path(name);
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![fill; len])
            .expect("write temp raw file should succeed");
        drop(file);
        path
    }

    #[test]
    fn open_aligns_capacity_up_to_512_boundary() {
        let path = temp_file_path("raw_file_align_up");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 1025])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");
        assert_eq!(media.size_bytes(), 1536);
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn open_accepts_file_without_complete_512_block() {
        let path = temp_file_path("raw_file_partial_tail");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 511])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");
        assert_eq!(media.size_bytes(), 512);
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn open_rejects_empty_file() {
        let path = temp_file_path("raw_file_empty");
        let file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        drop(file);

        match RawFileMedia::open(&path, false, 512) {
            Err(RawFileMediaError::NoUsableCapacity { actual_size_bytes }) => {
                assert_eq!(actual_size_bytes, 0);
            }
            Err(other) => panic!("unexpected error: {:?}", other),
            Ok(_) => panic!("open raw file media should fail"),
        }

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn force_read_only_rejects_write_even_when_file_is_writable() {
        let path = temp_file_path("raw_file_force_read_only");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 1024])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, true, 512).expect("open raw file media should succeed");
        let error = media
            .write_locked(0, &[1, 2, 3, 4])
            .expect_err("write should fail");
        assert_eq!(error, BackendError::InvalidParameter);
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn read_only_media_accepts_empty_adopt() {
        let path = temp_file_path("raw_file_read_only_adopt");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 1024])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, true, 512).expect("open raw file media should succeed");
        assert!(media.media_section_handle().is_none());
        assert_eq!(
            media
                .adopt_pending(Vec::new())
                .expect("empty adopt should not fail on a read-only media"),
            0
        );
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn read_locked_zero_fills_bytes_past_actual_eof() {
        let path = temp_file_path("raw_file_zero_fill_read");
        let mut data = vec![0u8; 513];
        data[512] = 0xA5;

        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&data)
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");
        let mut buffer = vec![0xFF; 512];
        media
            .read_locked(512, &mut buffer)
            .expect("read should succeed");
        assert_eq!(buffer[0], 0xA5);
        assert!(buffer[1..].iter().all(|byte| *byte == 0));
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn write_locked_drops_bytes_past_actual_eof() {
        let path = temp_file_path("raw_file_truncate_write");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 513])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");
        let write_data = vec![0x3C; 512];
        media
            .write_locked(512, &write_data)
            .expect("write should succeed");

        let actual_data = fs::read(&path).expect("read back temp raw file should succeed");
        assert_eq!(actual_data.len(), 513);
        assert_eq!(actual_data[512], 0x3C);

        let mut buffer = vec![0xFF; 512];
        media
            .read_locked(512, &mut buffer)
            .expect("read should succeed");
        assert_eq!(buffer[0], 0x3C);
        assert!(buffer[1..].iter().all(|byte| *byte == 0));
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn open_aligns_capacity_up_to_configured_sector_boundary() {
        let path = temp_file_path("raw_file_align_configured_sector");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 4097])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, false, 4096).expect("open raw file media should succeed");
        assert_eq!(media.size_bytes(), 8192);
        drop(media);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn aligned_file_exposes_stable_direct_pointers() {
        let path = temp_file_path("raw_file_direct");
        let mut file = OpenOptions::new()
            .create_new(true)
            .write(true)
            .open(&path)
            .expect("create temp raw file should succeed");
        file.write_all(&vec![0u8; 8192])
            .expect("write temp raw file should succeed");
        drop(file);

        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");
        assert!(media.media_section_handle().is_some());

        let payload = vec![0xA5u8; 4096];
        let target = media
            .target_ptr(4096, payload.len())
            .expect("aligned file should expose a write target");
        unsafe {
            std::ptr::copy_nonoverlapping(payload.as_ptr(), target, payload.len());
        }

        let source = media
            .source_ptr(4096, payload.len())
            .expect("aligned file should expose a read source");
        unsafe {
            assert_eq!(*source.add(payload.len() - 1), 0xA5);
        }

        let mut readback = vec![0u8; payload.len()];
        media
            .read_locked(4096, &mut readback)
            .expect("read should succeed");
        assert_eq!(readback, payload);

        media.flush().expect("flush should succeed");
        drop(media);
        let on_disk = fs::read(&path).expect("read back temp raw file should succeed");
        assert_eq!(on_disk[4096], 0xA5);

        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn read_only_media_exposes_no_direct_source() {
        let path = create_raw_file("raw_file_read_only_source", 8192, 0xA5);
        let media =
            RawFileMedia::open(&path, true, 512).expect("open raw file media should succeed");

        /* 只读盘既不交 section，也不交源指针：读 ACK 只能走可报错的
           read_bytes/read_locked 复制路径。 */
        assert!(media.mapping.is_none());
        assert!(media.media_section_handle().is_none());
        assert!(media.source_ptr(0, 512).is_none());
        assert!(media.target_ptr(0, 512).is_none());

        let mut buffer = vec![0u8; 4096];
        media
            .read_locked(0, &mut buffer)
            .expect("read-only read should use the file handle");
        assert!(buffer.iter().all(|byte| *byte == 0xA5));

        drop(media);
        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn mapped_read_and_write_wait_for_the_mapping_lock() {
        let path = create_raw_file("raw_file_mapping_lock", 8192, 0);
        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");
        assert!(media.mapping.is_some());

        /* Hold the lock exclusively and verify that a mapped read cannot
           finish until it is released. Without the lock this thread would
           return while the guard is still held. */
        std::thread::scope(|scope| {
            let guard = media
                .mapping_lock
                .write()
                .expect("raw file media mapping lock should not be poisoned");
            let (started_tx, started_rx) = std::sync::mpsc::channel();
            let (done_tx, done_rx) = std::sync::mpsc::channel();
            let media_ref = &media;
            scope.spawn(move || {
                started_tx.send(()).expect("send should succeed");
                let mut buffer = vec![0u8; 512];
                media_ref
                    .read_locked(0, &mut buffer)
                    .expect("mapped read should succeed");
                done_tx.send(()).expect("send should succeed");
            });
            started_rx
                .recv_timeout(Duration::from_secs(5))
                .expect("reader should start");
            assert_eq!(
                done_rx.recv_timeout(Duration::from_millis(250)),
                Err(RecvTimeoutError::Timeout),
                "mapped read must wait for the mapping lock"
            );
            drop(guard);
            done_rx
                .recv_timeout(Duration::from_secs(5))
                .expect("mapped read should finish once the lock is released");
        });

        /* Same check for the write side. */
        std::thread::scope(|scope| {
            let guard = media
                .mapping_lock
                .write()
                .expect("raw file media mapping lock should not be poisoned");
            let (started_tx, started_rx) = std::sync::mpsc::channel();
            let (done_tx, done_rx) = std::sync::mpsc::channel();
            let media_ref = &media;
            scope.spawn(move || {
                started_tx.send(()).expect("send should succeed");
                let payload = vec![0x5Au8; 512];
                media_ref
                    .write_locked(0, &payload)
                    .expect("mapped write should succeed");
                done_tx.send(()).expect("send should succeed");
            });
            started_rx
                .recv_timeout(Duration::from_secs(5))
                .expect("writer should start");
            assert_eq!(
                done_rx.recv_timeout(Duration::from_millis(250)),
                Err(RecvTimeoutError::Timeout),
                "mapped write must wait for the mapping lock"
            );
            drop(guard);
            done_rx
                .recv_timeout(Duration::from_secs(5))
                .expect("mapped write should finish once the lock is released");
        });

        drop(media);
        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }

    #[test]
    fn concurrent_mapped_reads_and_writes_do_not_tear() {
        let path = create_raw_file("raw_file_mapping_stress", 4096, 0);
        let media =
            RawFileMedia::open(&path, false, 512).expect("open raw file media should succeed");

        std::thread::scope(|scope| {
            let reader = &media;
            scope.spawn(move || {
                let mut buffer = vec![0u8; 4096];
                for _ in 0..1000 {
                    reader
                        .read_locked(0, &mut buffer)
                        .expect("mapped read should succeed");
                    let first = buffer[0];
                    assert!(
                        buffer.iter().all(|byte| *byte == first),
                        "a mapped read must not observe a half-written buffer"
                    );
                }
            });

            for iteration in 0..1000 {
                let fill = if iteration % 2 == 0 { 0xAA } else { 0x55 };
                media
                    .write_locked(0, &vec![fill; 4096])
                    .expect("mapped write should succeed");
            }
        });

        drop(media);
        fs::remove_file(&path).expect("remove temp raw file should succeed");
    }
}
