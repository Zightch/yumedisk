use std::fs::File;
use std::fs::OpenOptions;
use std::io;
use std::os::windows::fs::FileExt;
use std::path::Path;
use std::sync::Mutex;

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
    /// File-backed section shared with the miniport for page-direct delivery.
    /// `None` keeps the media on the locked copy path (for example when the
    /// file length is not sector-aligned or the section cannot be created).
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
        /* A file-backed section lets the miniport serve SRBs straight from the
        same pages. Only map when the file already covers the aligned
        capacity; otherwise keep the zero-fill tail semantics on the locked
        path. Failure to create the section is not fatal: the disk still
        works through read_locked/write_locked. */
        let mapping = if actual_size_bytes == size_bytes {
            FileMapping::new(&file, size_bytes, !read_only).ok()
        } else {
            None
        };

        Ok(Self {
            file: Mutex::new(file),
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
        /* 只读盘不把 section 交给微端口：它没有可写路径，读走 source pointer
           的 ack 指针链路就够，少一条跨进程映射。可写文件共享 section，由该盘
           的 PASSIVE_LEVEL media worker 按 SRB 锁页拷贝。 */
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
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    fn temp_file_path(name: &str) -> PathBuf {
        let unique = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system clock before epoch")
            .as_nanos();
        std::env::temp_dir().join(format!("{}_{}_raw.bin", name, unique))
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
}
