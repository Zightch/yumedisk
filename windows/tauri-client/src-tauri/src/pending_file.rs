//! 仅清理本次排他创建的临时文件。发布到最终路径时由调用方选择是否允许覆盖。
use std::fs::{self, File};
use std::io;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

pub struct PendingFile {
    path: PathBuf,
    file: Option<File>,
}
impl PendingFile {
    pub fn create(target: &Path) -> io::Result<Self> {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let id = NEXT.fetch_add(1, Ordering::Relaxed);
        let time = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let path =
            target.with_file_name(format!(".yumedisk-{}-{time}-{id}.tmp", std::process::id()));
        let file = File::create_new(&path)?;
        Ok(Self {
            path,
            file: Some(file),
        })
    }
    pub fn file(&mut self) -> &mut File {
        self.file.as_mut().unwrap()
    }

    pub fn replace(mut self, target: &Path) -> io::Result<()> {
        self.file.take();
        fs::rename(&self.path, target)?;
        self.path.clear();
        Ok(())
    }

    pub fn publish_new(mut self, target: &Path) -> io::Result<()> {
        self.file.take();
        #[cfg(windows)]
        {
            use std::os::windows::ffi::OsStrExt;
            use windows_sys::Win32::Storage::FileSystem::MoveFileW;
            fn wide(p: &Path) -> Vec<u16> {
                p.as_os_str().encode_wide().chain(Some(0)).collect()
            }
            let from = wide(&self.path);
            let to = wide(target);
            if to[..to.len() - 1].contains(&0) {
                return Err(io::ErrorKind::InvalidInput.into());
            }
            // MoveFileW 不替换已存在的目标，也不要求文件系统支持硬链接。
            if unsafe { MoveFileW(from.as_ptr(), to.as_ptr()) } == 0 {
                return Err(io::Error::last_os_error());
            }
            self.path.clear();
            Ok(())
        }
        #[cfg(not(windows))]
        fs::hard_link(&self.path, target)
    }
}

impl Drop for PendingFile {
    fn drop(&mut self) {
        self.file.take();
        if !self.path.as_os_str().is_empty() {
            let _ = fs::remove_file(&self.path);
        }
    }
}
