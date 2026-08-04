mod dictionary;
mod event;
mod file;
mod session_id;

pub use dictionary::DICTIONARY_FILE_FORMAT_MAJOR;
pub use dictionary::DICTIONARY_FILE_FORMAT_MINOR;
pub use dictionary::DictionaryCodecError;
pub use dictionary::DictionaryFileHeader;
pub use dictionary::DictionaryFileReadback;
pub use dictionary::DictionaryFileWriter;
pub use dictionary::DictionaryRecord;
pub use dictionary::ModuleDictionaryValue;
pub use dictionary::read_dictionary_file;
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

pub(crate) use dictionary::FILE_HEADER_BYTES as DICTIONARY_FILE_HEADER_BYTES;
pub(crate) use file::CHUNK_HEADER_BYTES;
pub(crate) use file::EVENT_FILE_HEADER_BYTES;
pub(crate) use file::encoded_chunk_bytes;

pub const EVENT_SCHEMA_MAJOR: u16 = 1;
pub const EVENT_SCHEMA_MINOR: u16 = 0;

pub mod provider {
    pub const CORE: u16 = 1;
    pub const WINAPI: u16 = 2;
    pub const PROCESS: u16 = 3;
    pub const PRODUCT: u16 = 4;
}
