//! Application-layer single-disk resource interface.
//!
//! `Media` remains the name used by hosts for one disk's resource and
//! lifetime management. It exposes the standard ByteIO operations plus host
//! callbacks consumed by BackendRust; it is defined here, not in BackendRust.

use std::sync::Arc;

use backend_rust::{DiskAccess, DiskCallbacks, Section};
use byteio::ByteIo;

/// Single-disk media resource owned by the application.
pub trait Media: ByteIo + DiskCallbacks {
    /// Page-delivery section handle when this media prefers Page access.
    fn section_handle(&self) -> Option<u64> {
        None
    }
}

/// The access choice and independent callbacks handed to BackendRust.
pub struct AttachedMedia {
    pub access: DiskAccess,
    pub callbacks: Arc<dyn DiskCallbacks>,
}

/// Media decides between Page(Section) and Slot(ByteIO); callbacks are always
/// supplied separately and never mixed into the ByteIO contract.
pub fn attach_media(media: Arc<dyn Media>) -> AttachedMedia {
    let callbacks: Arc<dyn DiskCallbacks> = media.clone();
    let access = match media.section_handle().filter(|handle| *handle != 0) {
        Some(handle) => DiskAccess::Page(Section {
            handle,
            size_bytes: media.size_bytes(),
        }),
        None => {
            let io: Arc<dyn ByteIo> = media;
            DiskAccess::Slot(io)
        }
    };
    AttachedMedia { access, callbacks }
}
