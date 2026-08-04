use std::fs;
use std::fs::File;
use std::fs::OpenOptions;
use std::io::BufReader;
use std::io::BufWriter;
use std::io::Write;
use std::path::Path;
use std::path::PathBuf;
use std::str::FromStr;

use thiserror::Error;

use super::ClockCalibration;
use super::SessionManifest;
use crate::schema::EVENT_SCHEMA_MAJOR;
use crate::schema::EVENT_SCHEMA_MINOR;
use crate::schema::EventFileError;
use crate::schema::EventFileHeader;
use crate::schema::EventFileReadback;
use crate::schema::EventFileWriter;
use crate::schema::EventRecord;
use crate::schema::SessionId;
use crate::schema::read_event_file;

const MANIFEST_FILE_NAME: &str = "manifest.json";
const EVENT_FILE_NAME: &str = "events-0001.bin";
const COMPLETE_MARKER_FILE_NAME: &str = "complete.marker";
const COMPLETE_MARKER: &[u8] = b"YDDR-COMPLETE 1\n";
const MAX_DIRECTORY_NAME_BYTES: usize = 128;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionConfig {
    pub directory_name: String,
    pub component: String,
    pub session_id: SessionId,
    pub session_generation: u64,
    pub started_utc_unix_ns: i64,
    pub clock: ClockCalibration,
}

impl SessionConfig {
    pub fn new(
        directory_name: impl Into<String>,
        component: impl Into<String>,
        session_id: SessionId,
        session_generation: u64,
        started_utc_unix_ns: i64,
        clock: ClockCalibration,
    ) -> Self {
        Self {
            directory_name: directory_name.into(),
            component: component.into(),
            session_id,
            session_generation,
            started_utc_unix_ns,
            clock,
        }
    }
}

pub struct SessionStore {
    directory: PathBuf,
    event_writer: EventFileWriter<BufWriter<File>>,
}

impl SessionStore {
    pub fn create(root: &Path, config: SessionConfig) -> Result<Self, StoreError> {
        validate_directory_name(&config.directory_name)?;
        validate_component(&config.component)?;
        if config.session_id.as_u128() == 0 {
            return Err(StoreError::InvalidSessionId);
        }
        if config.session_generation == 0 {
            return Err(StoreError::InvalidSessionGeneration);
        }
        if config.clock.frequency_hz == 0 {
            return Err(StoreError::InvalidClockFrequency);
        }

        fs::create_dir_all(root)?;
        let directory = root.join(&config.directory_name);
        fs::create_dir(&directory)?;

        let manifest = SessionManifest::new(
            config.component,
            config.session_id,
            config.session_generation,
            config.started_utc_unix_ns,
            config.clock,
        );
        write_manifest(&directory.join(MANIFEST_FILE_NAME), &manifest)?;

        let event_file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(directory.join(EVENT_FILE_NAME))?;
        let event_header = EventFileHeader::new(
            config.session_id,
            config.session_generation,
            config.clock.frequency_hz,
        );
        let mut event_writer = EventFileWriter::new(BufWriter::new(event_file), event_header)?;
        event_writer.flush()?;
        event_writer.get_ref().get_ref().sync_all()?;

        Ok(Self {
            directory,
            event_writer,
        })
    }

    pub fn directory(&self) -> &Path {
        &self.directory
    }

    pub fn write_events(&mut self, events: &[EventRecord]) -> Result<(), StoreError> {
        self.event_writer.write_chunk(events)?;
        Ok(())
    }

    pub fn finish(mut self) -> Result<PathBuf, StoreError> {
        self.event_writer.flush()?;
        self.event_writer.get_ref().get_ref().sync_all()?;

        let marker_path = self.directory.join(COMPLETE_MARKER_FILE_NAME);
        let mut marker = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(marker_path)?;
        marker.write_all(COMPLETE_MARKER)?;
        marker.flush()?;
        marker.sync_all()?;
        sync_directory(&self.directory)?;
        Ok(self.directory)
    }
}

#[derive(Debug, PartialEq, Eq)]
pub struct SessionReadback {
    pub manifest: SessionManifest,
    pub event_file: EventFileReadback,
    pub complete: bool,
}

pub fn read_session(directory: &Path) -> Result<SessionReadback, StoreError> {
    let manifest_file = File::open(directory.join(MANIFEST_FILE_NAME))?;
    let manifest: SessionManifest = serde_json::from_reader(BufReader::new(manifest_file))?;
    validate_manifest(&manifest)?;
    if manifest.event_files.as_slice() != [EVENT_FILE_NAME] {
        return Err(StoreError::InvalidManifest(
            "event_files must contain only events-0001.bin".to_string(),
        ));
    }

    let manifest_session_id = SessionId::from_str(&manifest.session_id)
        .map_err(|error| StoreError::InvalidManifest(error.to_string()))?;
    if manifest_session_id.as_u128() == 0 {
        return Err(StoreError::InvalidSessionId);
    }
    let event_file = File::open(directory.join(EVENT_FILE_NAME))?;
    let event_file = read_event_file(BufReader::new(event_file))?;
    if event_file.header.session_id != manifest_session_id {
        return Err(StoreError::InvalidManifest(
            "event file session id does not match manifest".to_string(),
        ));
    }
    if event_file.header.session_generation != manifest.session_generation {
        return Err(StoreError::InvalidManifest(
            "event file generation does not match manifest".to_string(),
        ));
    }
    if event_file.header.clock_frequency_hz != manifest.clock.frequency_hz {
        return Err(StoreError::InvalidManifest(
            "event file clock frequency does not match manifest".to_string(),
        ));
    }

    Ok(SessionReadback {
        manifest,
        event_file,
        complete: read_complete_marker(directory)?,
    })
}

#[derive(Debug, Error)]
pub enum StoreError {
    #[error("YDDR session store I/O failed: {0}")]
    Io(#[from] std::io::Error),
    #[error("YDDR event file failed: {0}")]
    EventFile(#[from] EventFileError),
    #[error("YDDR manifest JSON failed: {0}")]
    Json(#[from] serde_json::Error),
    #[error("invalid YDDR session directory name")]
    InvalidDirectoryName,
    #[error("invalid YDDR component name")]
    InvalidComponent,
    #[error("YDDR session generation must be non-zero")]
    InvalidSessionGeneration,
    #[error("YDDR session id must be non-zero")]
    InvalidSessionId,
    #[error("YDDR clock frequency must be non-zero")]
    InvalidClockFrequency,
    #[error("invalid YDDR manifest: {0}")]
    InvalidManifest(String),
}

fn write_manifest(path: &Path, manifest: &SessionManifest) -> Result<(), StoreError> {
    let file = OpenOptions::new().write(true).create_new(true).open(path)?;
    let mut writer = BufWriter::new(file);
    serde_json::to_writer_pretty(&mut writer, manifest)?;
    writer.write_all(b"\n")?;
    writer.flush()?;
    writer.get_ref().sync_all()?;
    Ok(())
}

fn validate_manifest(manifest: &SessionManifest) -> Result<(), StoreError> {
    if manifest.recorder != "yddr" {
        return Err(StoreError::InvalidManifest(
            "recorder must be yddr".to_string(),
        ));
    }
    if manifest.event_schema_major != EVENT_SCHEMA_MAJOR
        || manifest.event_schema_minor > EVENT_SCHEMA_MINOR
    {
        return Err(StoreError::InvalidManifest(format!(
            "unsupported event schema {}.{}",
            manifest.event_schema_major, manifest.event_schema_minor
        )));
    }
    validate_component(&manifest.component)?;
    if manifest.session_generation == 0 {
        return Err(StoreError::InvalidSessionGeneration);
    }
    if manifest.clock.frequency_hz == 0 {
        return Err(StoreError::InvalidClockFrequency);
    }
    Ok(())
}

fn validate_directory_name(value: &str) -> Result<(), StoreError> {
    if value.is_empty()
        || value.len() > MAX_DIRECTORY_NAME_BYTES
        || !value
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_'))
    {
        return Err(StoreError::InvalidDirectoryName);
    }
    Ok(())
}

fn read_complete_marker(directory: &Path) -> Result<bool, StoreError> {
    match fs::read(directory.join(COMPLETE_MARKER_FILE_NAME)) {
        Ok(bytes) if bytes == COMPLETE_MARKER => Ok(true),
        Ok(_) => Err(StoreError::InvalidManifest(
            "invalid complete.marker contents".to_string(),
        )),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(false),
        Err(error) => Err(StoreError::Io(error)),
    }
}

fn validate_component(value: &str) -> Result<(), StoreError> {
    if value.is_empty()
        || value.len() > 64
        || !value
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_'))
    {
        return Err(StoreError::InvalidComponent);
    }
    Ok(())
}

#[cfg(windows)]
fn sync_directory(_directory: &Path) -> Result<(), StoreError> {
    Ok(())
}

#[cfg(not(windows))]
fn sync_directory(directory: &Path) -> Result<(), StoreError> {
    File::open(directory)?.sync_all()?;
    Ok(())
}
