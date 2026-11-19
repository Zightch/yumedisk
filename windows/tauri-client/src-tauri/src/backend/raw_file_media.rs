/* The raw file media implementation lives in the shared host-media crate.
   This module keeps the existing `crate::backend::raw_file_media` import path. */
pub use host_media::RawFileMedia;
pub use host_media::RawFileMediaError;
