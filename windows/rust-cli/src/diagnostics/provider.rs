use std::fs;
use std::io;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::time::Instant;

use yddr::DiagnosticProvider;
use yddr::DiagnosticProviderAvailability;
use yddr::ProviderError;
use yddr::ProviderSession;
use yddr::WinApiObserver;
use yddr::WinApiObserverStatus;

pub(super) struct WinApiSidecarProvider {
    path: PathBuf,
    observer: Mutex<Option<Arc<WinApiObserver>>>,
}

impl WinApiSidecarProvider {
    pub(super) fn new(path: PathBuf) -> Self {
        Self {
            path,
            observer: Mutex::new(None),
        }
    }

    pub(super) fn path(&self) -> &Path {
        &self.path
    }

    pub(super) fn native_status(&self) -> Result<Option<WinApiObserverStatus>, String> {
        let observer = self
            .observer
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        observer
            .map(|observer| observer.status().map_err(|error| error.to_string()))
            .transpose()
    }

    fn load(&self) -> Result<Arc<WinApiObserver>, ProviderError> {
        let mut observer = self
            .observer
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if let Some(observer) = observer.as_ref() {
            return Ok(Arc::clone(observer));
        }
        let loaded = WinApiObserver::load(&self.path).map_err(|error| {
            ProviderError::new(format!(
                "cannot load WinAPI sidecar {:?}: {error}",
                self.path
            ))
        })?;
        *observer = Some(Arc::clone(&loaded));
        Ok(loaded)
    }

    fn is_loaded(&self) -> bool {
        self.observer
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .is_some()
    }
}

impl DiagnosticProvider for WinApiSidecarProvider {
    fn name(&self) -> &'static str {
        "winapi"
    }

    fn availability(&self) -> DiagnosticProviderAvailability {
        if self.is_loaded() {
            return DiagnosticProviderAvailability::Available;
        }
        match fs::metadata(&self.path) {
            Err(error) if error.kind() == io::ErrorKind::NotFound => {
                DiagnosticProviderAvailability::Unavailable
            }
            Ok(_) | Err(_) => DiagnosticProviderAvailability::Available,
        }
    }

    fn start(&self, session: ProviderSession, deadline: Instant) -> Result<(), ProviderError> {
        let observer = self.load()?;
        DiagnosticProvider::start(observer.as_ref(), session, deadline)
    }

    fn stop(&self, deadline: Instant) -> Result<(), ProviderError> {
        let observer = self
            .observer
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        match observer {
            Some(observer) => DiagnosticProvider::stop(observer.as_ref(), deadline),
            None => Ok(()),
        }
    }

    fn shutdown(&self, deadline: Instant) -> Result<(), ProviderError> {
        let observer = self
            .observer
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone();
        match observer {
            Some(observer) => DiagnosticProvider::shutdown(observer.as_ref(), deadline),
            None => Ok(()),
        }
    }
}

#[cfg(test)]
mod tests {
    use std::fs;

    use yddr::DiagnosticProvider;
    use yddr::DiagnosticProviderAvailability;

    use super::WinApiSidecarProvider;

    #[test]
    fn missing_sidecar_is_unavailable_but_existing_corrupt_file_is_not_hidden() {
        let root = std::env::temp_dir().join(format!(
            "rust-cli-yddr-sidecar-{}-{}",
            std::process::id(),
            unique_suffix()
        ));
        fs::create_dir_all(&root).expect("create sidecar test root");
        let path = root.join("yddr-winapi.dll");
        let provider = WinApiSidecarProvider::new(path.clone());

        assert_eq!(
            provider.availability(),
            DiagnosticProviderAvailability::Unavailable
        );
        fs::write(&path, b"not a portable executable").expect("write corrupt sidecar");
        assert_eq!(
            provider.availability(),
            DiagnosticProviderAvailability::Available
        );
        let error = match provider.load() {
            Ok(_) => panic!("corrupt sidecar must fail loudly"),
            Err(error) => error,
        };
        assert!(error.message().contains("cannot load WinAPI sidecar"));

        fs::remove_dir_all(root).expect("remove sidecar test root");
    }

    fn unique_suffix() -> u128 {
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("test clock")
            .as_nanos()
    }
}
