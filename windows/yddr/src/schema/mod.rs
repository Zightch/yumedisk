mod event;
mod file;
mod session_id;

pub use event::EVENT_HEADER_BYTES;
pub use event::EventCodecError;
pub use event::EventHeader;
pub use event::EventRecord;
pub use file::EVENT_FILE_FORMAT_MAJOR;
pub use file::EVENT_FILE_FORMAT_MINOR;
pub use file::EventFileError;
pub use file::EventFileHeader;
pub use file::EventFileReadback;
pub use file::EventFileWriter;
pub use file::read_event_file;
pub use session_id::SessionId;

pub const EVENT_SCHEMA_MAJOR: u16 = 1;
pub const EVENT_SCHEMA_MINOR: u16 = 0;

pub mod provider {
    pub const CORE: u16 = 1;
    pub const WINAPI: u16 = 2;
    pub const PROCESS: u16 = 3;
    pub const PRODUCT: u16 = 4;
}
