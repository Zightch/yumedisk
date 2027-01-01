//! Plugin ABI loading and validation.
//!
//! This crate owns the public `yumedisk-img` plugin description, entry symbol
//! and open request layout. `host-media` only sees the `img_instance` callback table.

use std::ffi::CStr;
use std::ffi::CString;
use std::ffi::c_char;
use std::ffi::c_void;
use std::path::Path;
use std::sync::Mutex;
use std::sync::PoisonError;

use host_media::ImgInstance;

use crate::ImageState;
use crate::PluginLoadErrorKind;

pub(crate) const ABI_VERSION: u32 = 2;
pub(crate) const ENTRY_SYMBOL: &str = "yumedisk_img_plugin_entry";
pub(crate) const EXTENSION_MAX: usize = 32;
pub(crate) const EXTENSION_COUNT_MAX: u32 = 64;
pub(crate) const FORMAT_NAME_MAX: usize = 64;

pub(crate) const IMG_STATUS_OK: i32 = 0;
pub(crate) const IMG_STATUS_IO_ERROR: i32 = 5;
pub(crate) const IMG_STATUS_LAYOUT_ERROR: i32 = 7;
pub(crate) const IMG_STATUS_PLUGIN_LOAD_FAILED: i32 = 12;

pub(crate) const IMG_OPEN_FLAG_OPEN_EXISTING: u32 = 1 << 0;
pub(crate) const IMG_OPEN_FLAG_MUST_CREATE: u32 = 1 << 2;
pub(crate) const IMG_OPEN_FLAG_READ_ONLY: u32 = 1 << 3;
pub(crate) const IMG_OPEN_FLAG_SAFE_REPAIR: u32 = 1 << 4;

pub(crate) type ImgPluginOpenFn =
    unsafe extern "C" fn(*const ImgOpenRequest, *mut ImgInstance, *mut ImgOpenResult) -> i32;

#[repr(C)]
pub(crate) struct ImgPluginDesc {
    pub abi_version: u32,
    pub struct_size: u32,
    pub extensions: *const *const c_char,
    pub extension_count: u32,
    pub reserved: u32,
    pub open: Option<ImgPluginOpenFn>,
}

#[repr(C)]
pub(crate) struct ImgOpenRequest {
    pub path: *const c_char,
    pub open_flags: u32,
    pub sector_size: u32,
    pub create_size_bytes: u64,
    pub reserved: *const c_void,
    pub reserved_size: u64,
}

#[repr(C)]
pub(crate) struct ImgOpenResult {
    pub struct_size: u32,
    pub image_state: u32,
}

const _: () = assert!(std::mem::size_of::<ImgPluginDesc>() == 32);
const _: () = assert!(std::mem::size_of::<ImgOpenRequest>() == 40);
const _: () = assert!(std::mem::size_of::<ImgOpenResult>() == 8);
const _: () = assert!(std::mem::size_of::<ImgInstance>() == 88);

type ImgPluginEntryFn = unsafe extern "system" fn() -> *const ImgPluginDesc;

pub(crate) struct PluginModule {
    #[cfg(windows)]
    handle: windows_sys::Win32::Foundation::HMODULE,
}

// The handle is only passed to LoadLibrary/GetProcAddress/FreeLibrary and the
// module is kept alive by `Arc<LoadedPlugin>` until the last media releases it.
unsafe impl Send for PluginModule {}
unsafe impl Sync for PluginModule {}

impl PluginModule {
    fn load(path: &Path) -> Result<Self, PluginLoadErrorKind> {
        #[cfg(windows)]
        {
            use std::iter;
            use std::os::windows::ffi::OsStrExt;
            use windows_sys::Win32::Foundation::GetLastError;
            use windows_sys::Win32::System::LibraryLoader::LoadLibraryExW;

            const LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR: u32 = 0x0000_0100;
            const LOAD_LIBRARY_SEARCH_APPLICATION_DIR: u32 = 0x0000_0200;
            const LOAD_LIBRARY_SEARCH_DEFAULT_DIRS: u32 = 0x0000_1000;

            let wide: Vec<u16> = path
                .as_os_str()
                .encode_wide()
                .chain(iter::once(0))
                .collect();
            let handle = unsafe {
                LoadLibraryExW(
                    wide.as_ptr(),
                    std::ptr::null_mut(),
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
                        | LOAD_LIBRARY_SEARCH_APPLICATION_DIR
                        | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS,
                )
            };
            if handle.is_null() {
                let code = unsafe { GetLastError() };
                return Err(PluginLoadErrorKind::ModuleLoadFailed(format!(
                    "LoadLibraryExW failed for {} (error {code})",
                    path.display()
                )));
            }
            Ok(Self { handle })
        }
        #[cfg(not(windows))]
        {
            let _ = path;
            Err(PluginLoadErrorKind::ModuleLoadFailed(
                "image plugins are only supported on Windows".to_string(),
            ))
        }
    }

    #[cfg(windows)]
    fn lookup_entry(&self) -> Option<ImgPluginEntryFn> {
        use windows_sys::Win32::System::LibraryLoader::GetProcAddress;

        let symbol = b"yumedisk_img_plugin_entry\0";
        let procedure = unsafe { GetProcAddress(self.handle, symbol.as_ptr()) };
        procedure.map(|function| unsafe {
            std::mem::transmute::<unsafe extern "system" fn() -> isize, ImgPluginEntryFn>(function)
        })
    }

    #[cfg(not(windows))]
    fn lookup_entry(&self) -> Option<ImgPluginEntryFn> {
        None
    }
}

impl Drop for PluginModule {
    fn drop(&mut self) {
        #[cfg(windows)]
        {
            unsafe {
                windows_sys::Win32::Foundation::FreeLibrary(self.handle);
            }
        }
    }
}

pub(crate) struct LoadedPlugin {
    pub(crate) name: String,
    pub(crate) file_name: String,
    pub(crate) extensions: Vec<String>,
    pub(crate) open: ImgPluginOpenFn,
    open_lock: Mutex<()>,
    _module: PluginModule,
}

pub(crate) fn load_plugin(
    path: &Path,
    name: String,
    file_name: String,
) -> Result<LoadedPlugin, PluginLoadErrorKind> {
    let module = PluginModule::load(path)?;
    let Some(entry) = module.lookup_entry() else {
        return Err(PluginLoadErrorKind::EntryMissing);
    };
    let description = unsafe { entry() };
    if description.is_null() {
        return Err(PluginLoadErrorKind::NullDescription);
    }

    /* Read only the two fixed leading fields before trusting the struct size. */
    let abi_version = unsafe { std::ptr::read(std::ptr::addr_of!((*description).abi_version)) };
    if abi_version != ABI_VERSION {
        return Err(PluginLoadErrorKind::AbiVersionMismatch {
            actual: abi_version,
            expected: ABI_VERSION,
        });
    }
    let struct_size = unsafe { std::ptr::read(std::ptr::addr_of!((*description).struct_size)) };
    let expected_struct_size = std::mem::size_of::<ImgPluginDesc>() as u32;
    if struct_size != expected_struct_size {
        return Err(PluginLoadErrorKind::StructSizeMismatch {
            actual: struct_size,
            expected: expected_struct_size,
        });
    }

    let description = unsafe { &*description };
    let Some(open) = description.open else {
        return Err(PluginLoadErrorKind::MissingOpen);
    };
    let extensions = validate_extensions(description)?;

    Ok(LoadedPlugin {
        name,
        file_name,
        extensions,
        open,
        open_lock: Mutex::new(()),
        _module: module,
    })
}

fn validate_extensions(description: &ImgPluginDesc) -> Result<Vec<String>, PluginLoadErrorKind> {
    if description.extension_count > EXTENSION_COUNT_MAX {
        return Err(PluginLoadErrorKind::ExtensionInvalid(format!(
            "too many extensions: {}",
            description.extension_count
        )));
    }
    if description.extension_count > 0 && description.extensions.is_null() {
        return Err(PluginLoadErrorKind::ExtensionInvalid(format!(
            "{} extensions with a null list",
            description.extension_count
        )));
    }

    let mut extensions = Vec::with_capacity(description.extension_count as usize);
    for index in 0..description.extension_count {
        let raw = unsafe { *description.extensions.add(index as usize) };
        if raw.is_null() {
            return Err(PluginLoadErrorKind::ExtensionInvalid(format!(
                "null extension at index {index}"
            )));
        }
        let bytes = unsafe { CStr::from_ptr(raw) }.to_bytes();
        let valid_length = (2..=EXTENSION_MAX).contains(&bytes.len());
        let valid_prefix = bytes.first() == Some(&b'.');
        let valid_chars = bytes.get(1..).is_some_and(|rest| {
            rest.iter().all(|byte| {
                byte.is_ascii_lowercase() || byte.is_ascii_digit() || *byte == b'_' || *byte == b'-'
            })
        });
        if !valid_length || !valid_prefix || !valid_chars {
            let text = String::from_utf8_lossy(bytes);
            return Err(PluginLoadErrorKind::ExtensionInvalid(format!(
                "invalid extension \"{text}\""
            )));
        }
        let extension = String::from_utf8(bytes.to_vec()).map_err(|_| {
            PluginLoadErrorKind::ExtensionInvalid("non-UTF-8 extension".to_string())
        })?;
        if extensions.iter().any(|existing| existing == &extension) {
            return Err(PluginLoadErrorKind::ExtensionInvalid(format!(
                "extension \"{extension}\" declared more than once"
            )));
        }
        extensions.push(extension);
    }
    Ok(extensions)
}

pub(crate) struct OpenCallError {
    pub status: i32,
    pub image_state: ImageState,
}

pub(crate) fn invoke_open(
    plugin: &LoadedPlugin,
    path: &CString,
    open_flags: u32,
    sector_size: u32,
    create_size_bytes: u64,
) -> Result<ImgInstance, OpenCallError> {
    let request = ImgOpenRequest {
        path: path.as_ptr(),
        open_flags,
        sector_size,
        create_size_bytes,
        reserved: std::ptr::null(),
        reserved_size: 0,
    };
    let _guard = plugin
        .open_lock
        .lock()
        .unwrap_or_else(PoisonError::into_inner);
    let mut io = ImgInstance::default();
    let mut result = ImgOpenResult {
        struct_size: std::mem::size_of::<ImgOpenResult>() as u32,
        image_state: ImageState::Unknown as u32,
    };
    let status = unsafe { (plugin.open)(&request, &mut io, &mut result) };
    let image_state = ImageState::from_raw(result.image_state);
    if status != IMG_STATUS_OK {
        if io.close.is_some() {
            unsafe {
                io.close_io();
            }
        }
        return Err(OpenCallError {
            status,
            image_state,
        });
    }
    if !io.is_complete() {
        if io.close.is_some() {
            unsafe {
                io.close_io();
            }
        }
        return Err(OpenCallError {
            status: IMG_STATUS_PLUGIN_LOAD_FAILED,
            image_state,
        });
    }
    Ok(io)
}

const PLUGIN_PREFIX: &str = "yumedisk-img.";
const PLUGIN_SUFFIX: &str = if cfg!(windows) { ".dll" } else { ".so" };

pub(crate) fn parse_plugin_filename(file_name: &str) -> Option<String> {
    let bytes = file_name.as_bytes();
    let prefix = PLUGIN_PREFIX.as_bytes();
    let suffix = PLUGIN_SUFFIX.as_bytes();
    if bytes.len() <= prefix.len() + suffix.len() {
        return None;
    }
    if !slice_matches(&bytes[..prefix.len()], prefix)
        || !slice_matches(&bytes[bytes.len() - suffix.len()..], suffix)
    {
        return None;
    }
    let name = &bytes[prefix.len()..bytes.len() - suffix.len()];
    // Normalize the format name part to ASCII lowercase before matching
    // reserved names, so yumedisk-img.auto / .AUTO / .AuTo (and raw variants)
    // are skipped on every filesystem.
    let folded: Vec<u8> = name.iter().map(u8::to_ascii_lowercase).collect();
    if folded.as_slice() == b"auto" || folded.as_slice() == b"raw" {
        return None;
    }
    if !is_valid_format_name_bytes(name) {
        return None;
    }
    String::from_utf8(name.to_vec()).ok()
}

fn slice_matches(text: &[u8], expected: &[u8]) -> bool {
    if cfg!(windows) {
        text.eq_ignore_ascii_case(expected)
    } else {
        text == expected
    }
}

fn is_valid_format_name_bytes(name: &[u8]) -> bool {
    if name.is_empty() || name.len() > FORMAT_NAME_MAX {
        return false;
    }
    let first = name[0];
    if !(first.is_ascii_lowercase() || first.is_ascii_digit()) {
        return false;
    }
    name[1..].iter().all(|byte| {
        byte.is_ascii_lowercase() || byte.is_ascii_digit() || *byte == b'_' || *byte == b'-'
    })
}

pub(crate) fn normalize_format_name(input: &str) -> Option<String> {
    let normalized = input.to_ascii_lowercase();
    is_valid_format_name_bytes(normalized.as_bytes()).then_some(normalized)
}

pub(crate) fn img_status_text(status: i32) -> &'static str {
    match status {
        0 => "ok",
        1 => "usage",
        2 => "invalid-argument",
        3 => "not-found",
        4 => "already-exists",
        5 => "io-error",
        6 => "unsupported",
        7 => "layout-error",
        8 => "no-memory",
        9 => "not-implemented",
        10 => "aborted",
        11 => "plugin-not-found",
        12 => "plugin-load-failed",
        13 => "plugin-entry-missing",
        14 => "plugin-abi-version-mismatch",
        15 => "plugin-struct-size-mismatch",
        16 => "plugin-extension-invalid",
        17 => "plugin-extension-conflict",
        18 => "plugin-no-match",
        _ => "unknown",
    }
}

#[cfg(test)]
mod tests {
    use super::ABI_VERSION;
    use super::ImgOpenResult;
    use super::normalize_format_name;
    use super::parse_plugin_filename;

    #[test]
    fn format_names_match_mkfs_rules() {
        assert_eq!(normalize_format_name("VDI").as_deref(), Some("vdi"));
        assert_eq!(normalize_format_name("vdi-1_a").as_deref(), Some("vdi-1_a"));
        assert!(normalize_format_name("").is_none());
        assert!(normalize_format_name("../evil").is_none());
        assert!(normalize_format_name("-abc").is_none());
        assert!(normalize_format_name("_abc").is_none());
        assert!(normalize_format_name("a.b").is_none());
        assert!(normalize_format_name("a b").is_none());
        assert!(normalize_format_name(&"a".repeat(65)).is_none());
        assert_eq!(ABI_VERSION, 2);
        assert_eq!(std::mem::size_of::<ImgOpenResult>(), 8);
    }

    #[test]
    fn reserved_plugin_filenames_are_skipped_in_any_case() {
        let suffix = if cfg!(windows) { ".dll" } else { ".so" };
        for variant in [
            "auto", "AUTO", "AuTo", "aUtO", "Auto", "raw", "RAW", "RaW", "rAw",
        ] {
            let file_name = format!("yumedisk-img.{variant}{suffix}");
            assert!(
                parse_plugin_filename(&file_name).is_none(),
                "reserved plugin file must be skipped: {file_name}"
            );
        }
    }

    #[cfg(windows)]
    #[test]
    fn plugin_filenames_are_matched_with_windows_case_rules() {
        assert_eq!(
            parse_plugin_filename("yumedisk-img.vdi.dll").as_deref(),
            Some("vdi")
        );
        assert_eq!(
            parse_plugin_filename("YUMEDISK-IMG.vdi.DLL").as_deref(),
            Some("vdi")
        );
        assert_eq!(
            parse_plugin_filename("yumedisk-img.vdi-1_a.dll").as_deref(),
            Some("vdi-1_a")
        );
        assert!(parse_plugin_filename("yumedisk-img.VDI.dll").is_none());
        assert!(parse_plugin_filename("yumedisk-img.RAW.dll").is_none());
        assert!(parse_plugin_filename("yumedisk-img..dll").is_none());
        assert!(parse_plugin_filename("yumedisk-img.dll").is_none());
        assert!(parse_plugin_filename("yumedisk-img.a.b.dll").is_none());
        assert!(parse_plugin_filename("yumedisk-img.bad name.dll").is_none());
        assert!(parse_plugin_filename("other.dll").is_none());
    }
}
