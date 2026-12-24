//! Process-wide driver ownership lock shared by `rust-cli_generic` and
//! `rust-cli_tests`.
//!
//! The lock is deliberately independent from the protocol single-instance
//! mutex: tests do not participate in protocol activation, and a generic
//! process starting with a `yumedisk://` URI must not mistake a busy driver
//! lock for a successful protocol forward.

/// Named mutex that guards ownership of the YumeDisk driver/AppKernel session.
pub(crate) const DRIVER_LOCK_NAME: &str = "Local\\YumeDisk.RustCli.Driver";

pub(crate) struct DriverLock {
    _inner: imp::NamedMutex,
}

impl DriverLock {
    pub(crate) fn acquire() -> Result<Self, String> {
        Self::acquire_named(DRIVER_LOCK_NAME)
    }

    pub(crate) fn acquire_named(name: &str) -> Result<Self, String> {
        imp::NamedMutex::acquire(name).map(|inner| Self { _inner: inner })
    }
}

fn busy_error(name: &str) -> String {
    format!("driver-lock-busy: driver is in use by another rust-cli process (lock={name})")
}

#[cfg(target_os = "windows")]
mod imp {
    use std::ffi::OsStr;
    use std::iter;
    use std::os::windows::ffi::OsStrExt;
    use std::ptr;

    use windows_sys::Win32::Foundation::{CloseHandle, ERROR_ALREADY_EXISTS, HANDLE};
    use windows_sys::Win32::Security::SECURITY_ATTRIBUTES;
    use windows_sys::Win32::System::Threading::CreateMutexW;

    use super::busy_error;

    pub(super) struct NamedMutex {
        handle: HANDLE,
    }

    impl NamedMutex {
        pub(super) fn acquire(name: &str) -> Result<Self, String> {
            let wide: Vec<u16> = OsStr::new(name)
                .encode_wide()
                .chain(iter::once(0))
                .collect();
            let handle =
                unsafe { CreateMutexW(ptr::null::<SECURITY_ATTRIBUTES>(), 0, wide.as_ptr()) };
            let last_error = std::io::Error::last_os_error();
            if handle.is_null() {
                return Err(format!(
                    "driver-lock-create-failed: {}",
                    std::io::Error::from_raw_os_error(
                        last_error.raw_os_error().unwrap_or_default()
                    )
                ));
            }
            if last_error.raw_os_error().unwrap_or_default() as u32 == ERROR_ALREADY_EXISTS {
                unsafe {
                    CloseHandle(handle);
                }
                return Err(busy_error(name));
            }
            Ok(Self { handle })
        }
    }

    impl Drop for NamedMutex {
        fn drop(&mut self) {
            if !self.handle.is_null() {
                unsafe {
                    CloseHandle(self.handle);
                }
            }
        }
    }
}

#[cfg(not(target_os = "windows"))]
mod imp {
    use std::collections::BTreeSet;
    use std::sync::Mutex;
    use std::sync::OnceLock;

    use super::busy_error;

    fn held() -> &'static Mutex<BTreeSet<String>> {
        static HELD: OnceLock<Mutex<BTreeSet<String>>> = OnceLock::new();
        HELD.get_or_init(|| Mutex::new(BTreeSet::new()))
    }

    pub(super) struct NamedMutex {
        name: String,
    }

    impl NamedMutex {
        pub(super) fn acquire(name: &str) -> Result<Self, String> {
            let mut guard = held()
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            if !guard.insert(name.to_string()) {
                return Err(busy_error(name));
            }
            Ok(Self {
                name: name.to_string(),
            })
        }
    }

    impl Drop for NamedMutex {
        fn drop(&mut self) {
            let mut guard = held()
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            guard.remove(&self.name);
        }
    }
}

#[cfg(test)]
mod tests {
    use std::sync::atomic::AtomicU64;
    use std::sync::atomic::Ordering;

    use super::DriverLock;

    fn unique_lock_name(tag: &str) -> String {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        format!(
            "Local\\YumeDisk.RustCli.DriverTest-{}-{tag}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        )
    }

    #[test]
    fn second_acquire_reports_driver_busy_until_released() {
        let name = unique_lock_name("busy");
        let first = DriverLock::acquire_named(&name).expect("first lock should succeed");
        let error = DriverLock::acquire_named(&name)
            .err()
            .expect("second lock must fail");
        assert!(
            error.starts_with("driver-lock-busy:"),
            "unexpected error: {error}"
        );
        assert!(
            error.contains("driver"),
            "error should mention driver occupancy"
        );
        drop(first);
        let _again = DriverLock::acquire_named(&name).expect("lock should be reusable");
    }
}
