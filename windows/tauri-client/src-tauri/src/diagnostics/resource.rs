use std::ffi::OsStr;
use std::fs;
use std::fs::File;
use std::fs::OpenOptions;
use std::io;
use std::io::Read;
use std::io::Write;
use std::os::windows::ffi::OsStrExt;
use std::path::Path;
use std::path::PathBuf;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use sha2::Digest;
use sha2::Sha256;
use windows_sys::Win32::Storage::FileSystem::MOVEFILE_REPLACE_EXISTING;
use windows_sys::Win32::Storage::FileSystem::MOVEFILE_WRITE_THROUGH;
use windows_sys::Win32::Storage::FileSystem::MoveFileExW;

const WINAPI_DLL_NAME: &str = "yddr-winapi.dll";
const EMBEDDED_WINAPI_DLL: &[u8] = include_bytes!(env!("YDDR_WINAPI_EMBEDDED_DLL"));
const COPY_BUFFER_BYTES: usize = 64 * 1024;
const TEMP_FILE_ATTEMPTS: usize = 32;

static TEMP_FILE_SEQUENCE: AtomicU64 = AtomicU64::new(1);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum DeploymentOutcome {
    Reused,
    Replaced,
}

pub(super) fn deploy(yumedisk_root: &Path) -> Result<PathBuf, String> {
    fs::create_dir_all(yumedisk_root).map_err(|error| {
        format!(
            "cannot create YDDR resource directory {:?}: {error}",
            yumedisk_root
        )
    })?;
    let destination = yumedisk_root.join(WINAPI_DLL_NAME);
    deploy_resource(&destination, EMBEDDED_WINAPI_DLL).map_err(|error| {
        format!(
            "cannot deploy embedded YDDR WinAPI observer to {:?}: {error}",
            destination
        )
    })?;
    Ok(destination)
}

fn deploy_resource(destination: &Path, bytes: &[u8]) -> io::Result<DeploymentOutcome> {
    let expected = hash_bytes(bytes);
    match hash_file(destination) {
        Ok(current) if current == expected => return Ok(DeploymentOutcome::Reused),
        Ok(_) => {}
        Err(error) if error.kind() == io::ErrorKind::NotFound => {}
        Err(error) => return Err(error),
    }

    let parent = destination.parent().ok_or_else(|| {
        io::Error::new(
            io::ErrorKind::InvalidInput,
            "YDDR resource destination has no parent directory",
        )
    })?;
    fs::create_dir_all(parent)?;
    let (temporary, mut file) = create_temporary_file(parent, destination)?;
    let result = (|| {
        file.write_all(bytes)?;
        file.sync_all()?;
        drop(file);
        replace_file(&temporary, destination)?;
        if hash_file(destination)? != expected {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "deployed YDDR resource SHA-256 does not match the embedded resource",
            ));
        }
        Ok(DeploymentOutcome::Replaced)
    })();
    if result.is_err() {
        let _ = fs::remove_file(&temporary);
    }
    result
}

fn create_temporary_file(parent: &Path, destination: &Path) -> io::Result<(PathBuf, File)> {
    let file_name = destination
        .file_name()
        .and_then(OsStr::to_str)
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "invalid resource file name"))?;
    for _ in 0..TEMP_FILE_ATTEMPTS {
        let sequence = TEMP_FILE_SEQUENCE.fetch_add(1, Ordering::Relaxed);
        let temporary = parent.join(format!(
            ".{file_name}.{}.{}.tmp",
            std::process::id(),
            sequence
        ));
        match OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&temporary)
        {
            Ok(file) => return Ok((temporary, file)),
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(error) => return Err(error),
        }
    }
    Err(io::Error::new(
        io::ErrorKind::AlreadyExists,
        "cannot allocate a unique YDDR resource temporary file",
    ))
}

fn replace_file(source: &Path, destination: &Path) -> io::Result<()> {
    let source = wide_path(source);
    let destination = wide_path(destination);
    // SAFETY: both paths are NUL-terminated UTF-16 buffers that remain alive for the call.
    let moved = unsafe {
        MoveFileExW(
            source.as_ptr(),
            destination.as_ptr(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
        )
    };
    if moved == 0 {
        Err(io::Error::last_os_error())
    } else {
        Ok(())
    }
}

fn wide_path(path: &Path) -> Vec<u16> {
    path.as_os_str().encode_wide().chain(Some(0)).collect()
}

fn hash_file(path: &Path) -> io::Result<[u8; 32]> {
    let mut file = File::open(path)?;
    let mut hasher = Sha256::new();
    let mut buffer = [0u8; COPY_BUFFER_BYTES];
    loop {
        let read = file.read(&mut buffer)?;
        if read == 0 {
            break;
        }
        hasher.update(&buffer[..read]);
    }
    Ok(hasher.finalize().into())
}

fn hash_bytes(bytes: &[u8]) -> [u8; 32] {
    Sha256::digest(bytes).into()
}

#[cfg(test)]
mod tests {
    use std::fs;
    use std::path::PathBuf;

    use super::DeploymentOutcome;
    use super::deploy_resource;
    use super::hash_bytes;

    #[test]
    fn sha256_uses_the_standard_digest() {
        assert_eq!(
            hex(&hash_bytes(b"abc")),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    #[allow(clippy::permissions_set_readonly_false)]
    fn deployment_reuses_identical_bytes_and_atomically_replaces_different_bytes() {
        let root = temporary_root();
        fs::create_dir_all(&root).expect("create test root");
        let destination = root.join("yddr-winapi.dll");

        assert_eq!(
            deploy_resource(&destination, b"first").expect("deploy first resource"),
            DeploymentOutcome::Replaced
        );
        let mut permissions = fs::metadata(&destination)
            .expect("read deployed metadata")
            .permissions();
        permissions.set_readonly(true);
        fs::set_permissions(&destination, permissions).expect("make deployed resource read-only");
        assert_eq!(
            deploy_resource(&destination, b"first").expect("reuse identical resource"),
            DeploymentOutcome::Reused
        );

        let mut permissions = fs::metadata(&destination)
            .expect("read reused metadata")
            .permissions();
        permissions.set_readonly(false);
        fs::set_permissions(&destination, permissions).expect("make resource replaceable");
        assert_eq!(
            deploy_resource(&destination, b"second").expect("replace changed resource"),
            DeploymentOutcome::Replaced
        );
        assert_eq!(fs::read(&destination).expect("read replacement"), b"second");
        assert!(fs::read_dir(&root).expect("read test root").all(|entry| {
            !entry
                .expect("read directory entry")
                .path()
                .to_string_lossy()
                .ends_with(".tmp")
        }));

        fs::remove_dir_all(root).expect("remove test root");
    }

    fn temporary_root() -> PathBuf {
        std::env::temp_dir().join(format!(
            "tauri-client-yddr-resource-{}-{}",
            std::process::id(),
            unique_suffix()
        ))
    }

    fn unique_suffix() -> u128 {
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("test clock")
            .as_nanos()
    }

    fn hex(bytes: &[u8]) -> String {
        bytes.iter().map(|byte| format!("{byte:02x}")).collect()
    }
}
