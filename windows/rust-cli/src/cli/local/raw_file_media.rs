/* Media implementation lives in the shared host-media crate; this module keeps
   the existing `crate::cli::local::raw_file_media` import path. */
pub use host_media::RawFileMedia;
pub use host_media::RawFileMediaError;
