use std::ffi::CStr;
use std::ffi::c_char;
use std::ffi::c_void;
use std::fmt;
use std::mem::transmute;
use std::os::windows::ffi::OsStrExt;
use std::path::Path;
use std::path::PathBuf;

use thiserror::Error;

use super::abi::ActivateIncidentFn;
use super::abi::GetAbiVersionFn;
use super::abi::InitializeFn;
use super::abi::NativeHost;
use super::abi::QueryCoverageFn;
use super::abi::QueryStatusFn;
use super::abi::RESULT_OK;
use super::abi::ShutdownFn;
use super::abi::StartSessionFn;
use super::abi::StopSessionFn;
use super::abi::result_name;
use crate::AbiVersion;

const LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR: u32 = 0x0000_0100;
const LOAD_LIBRARY_SEARCH_DEFAULT_DIRS: u32 = 0x0000_1000;

#[derive(Clone, Copy)]
pub(crate) struct NativeExports {
    pub(crate) initialize: InitializeFn,
    pub(crate) start_session: StartSessionFn,
    pub(crate) activate_incident: ActivateIncidentFn,
    pub(crate) stop_session: StopSessionFn,
    pub(crate) query_status: QueryStatusFn,
    pub(crate) query_coverage: QueryCoverageFn,
    pub(crate) shutdown: ShutdownFn,
}

pub(crate) struct LoadedWinApi {
    module: usize,
    pub(crate) exports: NativeExports,
    initialized: bool,
}

impl LoadedWinApi {
    pub(crate) fn open(path: &Path) -> Result<Self, WinApiLoadError> {
        let canonical = canonical_dll_path(path)?;
        let wide = wide_path(&canonical)?;
        // SAFETY: the path is NUL-terminated and remains alive for this call. Search flags only
        // permit the DLL's directory and the process default safe directories.
        let module = unsafe {
            LoadLibraryExW(
                wide.as_ptr(),
                std::ptr::null_mut(),
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS,
            )
        };
        if module.is_null() {
            return Err(WinApiLoadError::LoadFailed {
                path: canonical,
                system_error: last_error(),
            });
        }
        let module_value = module as usize;
        let result = unsafe { resolve_exports(module) };
        let (get_abi_version, exports) = match result {
            Ok(exports) => exports,
            Err(error) => {
                // SAFETY: initialization has not run, so the library has no live callbacks or
                // worker threads and can be released on this failure path.
                unsafe { FreeLibrary(module) };
                return Err(error);
            }
        };
        let mut native_version = AbiVersion {
            struct_bytes: 0,
            major: 0,
            minor: 0,
        };
        // SAFETY: the export table was resolved from the loaded module and the output pointer is
        // valid for the call.
        let result = unsafe { get_abi_version(&mut native_version) };
        if result != RESULT_OK {
            // SAFETY: no initialization has occurred.
            unsafe { FreeLibrary(module) };
            return Err(WinApiLoadError::NativeCall {
                operation: "get_abi_version",
                result,
            });
        }
        validate_native_abi(native_version).inspect_err(|_| {
            // SAFETY: no initialization has occurred.
            unsafe { FreeLibrary(module) };
        })?;
        Ok(Self {
            module: module_value,
            exports,
            initialized: false,
        })
    }

    pub(crate) fn initialize(&mut self, host: &NativeHost) -> Result<(), WinApiLoadError> {
        // SAFETY: the host table and process-lifetime callback context remain valid after a
        // successful initialization.
        let result = unsafe { (self.exports.initialize)(host) };
        if result != RESULT_OK {
            return Err(WinApiLoadError::NativeCall {
                operation: "initialize",
                result,
            });
        }
        self.initialized = true;
        Ok(())
    }

    pub(crate) fn module(&self) -> usize {
        self.module
    }
}

impl Drop for LoadedWinApi {
    fn drop(&mut self) {
        if !self.initialized && self.module != 0 {
            // SAFETY: an uninitialized module has no live YDDR workers or callbacks.
            unsafe { FreeLibrary(self.module as *mut c_void) };
        }
    }
}

unsafe fn resolve_exports(
    module: *mut c_void,
) -> Result<(GetAbiVersionFn, NativeExports), WinApiLoadError> {
    let get_abi_version = resolve_address(module, c"yddr_winapi_get_abi_version")?;
    let initialize = resolve_address(module, c"yddr_winapi_initialize")?;
    let start_session = resolve_address(module, c"yddr_winapi_start_session")?;
    let activate_incident = resolve_address(module, c"yddr_winapi_activate_incident")?;
    let stop_session = resolve_address(module, c"yddr_winapi_stop_session")?;
    let query_status = resolve_address(module, c"yddr_winapi_query_status")?;
    let query_coverage = resolve_address(module, c"yddr_winapi_query_coverage")?;
    let shutdown = resolve_address(module, c"yddr_winapi_shutdown")?;
    // SAFETY: every address came from the exact required export name and each C ABI signature is
    // fixed by yddr_winapi.h.
    Ok(unsafe {
        (
            transmute::<*mut c_void, GetAbiVersionFn>(get_abi_version),
            NativeExports {
                initialize: transmute::<*mut c_void, InitializeFn>(initialize),
                start_session: transmute::<*mut c_void, StartSessionFn>(start_session),
                activate_incident: transmute::<*mut c_void, ActivateIncidentFn>(activate_incident),
                stop_session: transmute::<*mut c_void, StopSessionFn>(stop_session),
                query_status: transmute::<*mut c_void, QueryStatusFn>(query_status),
                query_coverage: transmute::<*mut c_void, QueryCoverageFn>(query_coverage),
                shutdown: transmute::<*mut c_void, ShutdownFn>(shutdown),
            },
        )
    })
}

fn resolve_address(
    module: *mut c_void,
    name: &'static CStr,
) -> Result<*mut c_void, WinApiLoadError> {
    // SAFETY: module is a live HMODULE and name is NUL-terminated.
    let address = unsafe { GetProcAddress(module, name.as_ptr()) };
    if address.is_null() {
        return Err(WinApiLoadError::MissingExport(
            name.to_string_lossy().into_owned(),
        ));
    }
    Ok(address)
}

fn validate_native_abi(native: AbiVersion) -> Result<(), WinApiLoadError> {
    let host = AbiVersion::current();
    if host.is_compatible_with(native) {
        Ok(())
    } else {
        Err(WinApiLoadError::AbiMismatch { host, native })
    }
}

fn canonical_dll_path(path: &Path) -> Result<PathBuf, WinApiLoadError> {
    let canonical = std::fs::canonicalize(path).map_err(|source| WinApiLoadError::Path {
        path: path.to_path_buf(),
        source,
    })?;
    if !canonical.is_file() {
        return Err(WinApiLoadError::NotAFile(canonical));
    }
    Ok(canonical)
}

fn wide_path(path: &Path) -> Result<Vec<u16>, WinApiLoadError> {
    let mut wide: Vec<_> = path.as_os_str().encode_wide().collect();
    if wide.contains(&0) {
        return Err(WinApiLoadError::InteriorNul(path.to_path_buf()));
    }
    wide.push(0);
    Ok(wide)
}

fn last_error() -> u32 {
    // SAFETY: GetLastError has no preconditions.
    unsafe { GetLastError() }
}

#[derive(Debug, Error)]
pub enum WinApiLoadError {
    #[error("WinAPI observer path {path:?} is unavailable: {source}")]
    Path {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("WinAPI observer path is not a file: {0:?}")]
    NotAFile(PathBuf),
    #[error("WinAPI observer path contains an interior NUL: {0:?}")]
    InteriorNul(PathBuf),
    #[error("failed to load WinAPI observer {path:?}: Windows error {system_error}")]
    LoadFailed { path: PathBuf, system_error: u32 },
    #[error("WinAPI observer is missing required export {0}")]
    MissingExport(String),
    #[error(
        "WinAPI observer ABI mismatch: host={}.{}, native={}.{}",
        host.major,
        host.minor,
        native.major,
        native.minor
    )]
    AbiMismatch {
        host: AbiVersion,
        native: AbiVersion,
    },
    #[error(
        "WinAPI observer {operation} failed with native result {result} ({})",
        result_name(*result)
    )]
    NativeCall {
        operation: &'static str,
        result: u32,
    },
}

impl fmt::Debug for LoadedWinApi {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("LoadedWinApi")
            .field("module", &format_args!("{:#x}", self.module))
            .field("initialized", &self.initialized)
            .finish_non_exhaustive()
    }
}

#[link(name = "Kernel32")]
unsafe extern "system" {
    fn LoadLibraryExW(path: *const u16, file: *mut c_void, flags: u32) -> *mut c_void;
    fn GetProcAddress(module: *mut c_void, name: *const c_char) -> *mut c_void;
    fn FreeLibrary(module: *mut c_void) -> i32;
    fn GetLastError() -> u32;
}

#[cfg(test)]
mod tests {
    use std::fs;
    use std::sync::atomic::AtomicU64;
    use std::sync::atomic::Ordering;
    use std::time::SystemTime;
    use std::time::UNIX_EPOCH;

    use super::LoadedWinApi;
    use super::WinApiLoadError;
    use super::validate_native_abi;
    use crate::AbiVersion;

    static NEXT_FILE: AtomicU64 = AtomicU64::new(1);

    #[test]
    fn loader_rejects_corrupt_files_and_modules_without_exports() {
        let path = temporary_path("corrupt.dll");
        fs::write(&path, b"not a portable executable").expect("write corrupt DLL");
        assert!(matches!(
            LoadedWinApi::open(&path),
            Err(WinApiLoadError::LoadFailed { .. })
        ));
        fs::remove_file(&path).expect("remove corrupt DLL");

        let system_root = std::env::var_os("SystemRoot").expect("SystemRoot");
        let version_dll = std::path::Path::new(&system_root)
            .join("System32")
            .join("version.dll");
        assert!(matches!(
            LoadedWinApi::open(&version_dll),
            Err(WinApiLoadError::MissingExport(_))
        ));
    }

    #[test]
    fn abi_validation_rejects_major_and_future_minor_versions() {
        let current = AbiVersion::current();
        assert!(validate_native_abi(current).is_ok());
        assert!(matches!(
            validate_native_abi(AbiVersion {
                major: current.major + 1,
                ..current
            }),
            Err(WinApiLoadError::AbiMismatch { .. })
        ));
        assert!(matches!(
            validate_native_abi(AbiVersion {
                minor: current.minor + 1,
                ..current
            }),
            Err(WinApiLoadError::AbiMismatch { .. })
        ));
    }

    fn temporary_path(label: &str) -> std::path::PathBuf {
        let sequence = NEXT_FILE.fetch_add(1, Ordering::Relaxed);
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("test clock")
            .as_nanos();
        std::env::temp_dir().join(format!(
            "yddr-winapi-loader-{}-{now}-{sequence}-{label}",
            std::process::id()
        ))
    }
}
