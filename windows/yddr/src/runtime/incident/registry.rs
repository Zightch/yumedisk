use std::fmt;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::Weak;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;

use thiserror::Error;

use super::SnapshotCapture;
use super::SnapshotRequestContext;

const MAX_SNAPSHOT_PROVIDERS: usize = 64;

pub(crate) type SnapshotCallback =
    dyn Fn(SnapshotRequestContext) -> SnapshotCapture + Send + Sync + 'static;

pub(crate) struct RegisteredSnapshotProvider {
    pub registration_id: u64,
    pub source_id: u32,
    pub snapshot_kind: u32,
    pub callback: Arc<SnapshotCallback>,
}

impl Clone for RegisteredSnapshotProvider {
    fn clone(&self) -> Self {
        Self {
            registration_id: self.registration_id,
            source_id: self.source_id,
            snapshot_kind: self.snapshot_kind,
            callback: Arc::clone(&self.callback),
        }
    }
}

#[derive(Default)]
pub(crate) struct SnapshotRegistry {
    next_registration_id: AtomicU64,
    providers: Mutex<Vec<RegisteredSnapshotProvider>>,
}

impl SnapshotRegistry {
    pub(crate) fn register<F>(
        self: &Arc<Self>,
        source_id: u32,
        snapshot_kind: u32,
        callback: F,
    ) -> Result<SnapshotProviderRegistration, SnapshotRegistrationError>
    where
        F: Fn(SnapshotRequestContext) -> SnapshotCapture + Send + Sync + 'static,
    {
        if source_id == 0 {
            return Err(SnapshotRegistrationError::InvalidSource);
        }
        if snapshot_kind == 0 {
            return Err(SnapshotRegistrationError::InvalidKind);
        }
        let mut providers = lock_unpoisoned(&self.providers);
        if providers.len() >= MAX_SNAPSHOT_PROVIDERS {
            return Err(SnapshotRegistrationError::Capacity {
                maximum: MAX_SNAPSHOT_PROVIDERS,
            });
        }
        let registration_id = next_nonzero(&self.next_registration_id);
        providers.push(RegisteredSnapshotProvider {
            registration_id,
            source_id,
            snapshot_kind,
            callback: Arc::new(callback),
        });
        Ok(SnapshotProviderRegistration {
            registry: Arc::downgrade(self),
            registration_id,
        })
    }

    pub(crate) fn providers(&self) -> Vec<RegisteredSnapshotProvider> {
        lock_unpoisoned(&self.providers).clone()
    }

    pub(crate) fn len(&self) -> usize {
        lock_unpoisoned(&self.providers).len()
    }

    fn unregister(&self, registration_id: u64) {
        let mut providers = lock_unpoisoned(&self.providers);
        if let Some(index) = providers
            .iter()
            .position(|provider| provider.registration_id == registration_id)
        {
            providers.swap_remove(index);
        }
    }
}

pub struct SnapshotProviderRegistration {
    registry: Weak<SnapshotRegistry>,
    registration_id: u64,
}

impl fmt::Debug for SnapshotProviderRegistration {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter
            .debug_struct("SnapshotProviderRegistration")
            .field("registration_id", &self.registration_id)
            .finish_non_exhaustive()
    }
}

impl Drop for SnapshotProviderRegistration {
    fn drop(&mut self) {
        if let Some(registry) = self.registry.upgrade() {
            registry.unregister(self.registration_id);
        }
    }
}

#[derive(Debug, Clone, Error, PartialEq, Eq)]
pub enum SnapshotRegistrationError {
    #[error("YDDR snapshot source ID must be non-zero")]
    InvalidSource,
    #[error("YDDR snapshot kind must be non-zero")]
    InvalidKind,
    #[error("YDDR snapshot provider capacity is exhausted: maximum={maximum}")]
    Capacity { maximum: usize },
}

fn next_nonzero(counter: &AtomicU64) -> u64 {
    loop {
        let id = counter.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
        if id != 0 {
            return id;
        }
    }
}

fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}
