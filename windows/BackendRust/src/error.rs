//! Public error types.

use std::sync::Arc;

use crate::media::Media;

/// Error returned by `Session::open`.
#[derive(Debug, thiserror::Error, Clone, PartialEq, Eq)]
pub enum SessionError {
    #[error("invalid session config")]
    InvalidConfig,
    #[error("appkernel failed with status 0x{0:08X}")]
    AppKernel(i32),
    #[error("win32 call failed with error {0}")]
    Win32(u32),
}

/// Error type used only by the `Media` interface.
#[derive(Debug, thiserror::Error, Clone, PartialEq, Eq)]
pub enum BackendError {
    #[error("invalid parameter")]
    InvalidParameter,
    #[error("session not open")]
    SessionNotOpen,
}

/// Error kind carried by `CreateDiskError`.
#[derive(Debug, thiserror::Error, Clone, PartialEq, Eq)]
pub enum CreateDiskErrorKind {
    #[error("invalid disk params")]
    InvalidConfig,
    #[error("media size does not match the disk geometry")]
    MediaSizeMismatch,
    #[error("device id is already in use")]
    DeviceIdInUse,
    #[error("no free device id")]
    NoFreeDeviceId,
    #[error("appkernel failed with status 0x{0:08X}")]
    AppKernel(i32),
    #[error("session is closing")]
    SessionClosing,
}

/// Error returned by `Session::create_disk`.
///
/// On every failure the media object is kept inside the error and can be taken
/// back with [`CreateDiskError::into_media`].
pub struct CreateDiskError {
    pub kind: CreateDiskErrorKind,
    media: Option<Arc<dyn Media>>,
}

impl CreateDiskError {
    pub(crate) fn new(kind: CreateDiskErrorKind, media: Arc<dyn Media>) -> Self {
        Self {
            kind,
            media: Some(media),
        }
    }

    /// Return the media object that failed to become a disk.
    pub fn into_media(self) -> Option<Arc<dyn Media>> {
        self.media
    }
}

impl std::fmt::Debug for CreateDiskError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("CreateDiskError")
            .field("kind", &self.kind)
            .finish()
    }
}

impl std::fmt::Display for CreateDiskError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        self.kind.fmt(f)
    }
}

impl std::error::Error for CreateDiskError {}

/// Error returned by `Disk::remove`.
#[derive(Debug, thiserror::Error, Clone, PartialEq, Eq)]
pub enum RemoveError {
    #[error("session is closing")]
    SessionClosing,
    #[error("disk is still being created")]
    DiskCreating,
    #[error("remove failed with status 0x{0:08X}")]
    RemoveFailed(i32),
}

/// Error returned by `Disk::notify_data_changed`.
#[derive(Debug, thiserror::Error, Clone, PartialEq, Eq)]
pub enum NotifyError {
    #[error("session is closing")]
    SessionClosing,
    #[error("disk is gone")]
    DiskGone,
    #[error("disk is not running")]
    NotRunning,
    #[error("appkernel failed with status 0x{0:08X}")]
    AppKernel(i32),
}
