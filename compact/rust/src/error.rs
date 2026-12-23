use std::fmt;

/// Stable error categories returned by the codec and [`crate::CompactSession`].
///
/// The labels match the shared Go implementation so vectors and protocol
/// error mapping stay comparable across languages.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum ErrorKind {
    RawTooLarge,
    EmptyInput,
    NotSolidByte,
    UnknownCodec,
    BodyTooLarge,
    InvalidExpectedLength,
    TruncatedBody,
    DecompressFailed,
    LengthMismatch,
    OutputTooLarge,
    TrailingBytes,
    EncoderUnavailable,
    UnsupportedVersion,
    InvalidTransform,
}

impl ErrorKind {
    /// Stable snake_case label for this category.
    pub const fn kind_label(self) -> &'static str {
        match self {
            Self::RawTooLarge => "raw_too_large",
            Self::EmptyInput => "empty_input",
            Self::NotSolidByte => "not_solid_byte",
            Self::UnknownCodec => "unknown_codec",
            Self::BodyTooLarge => "body_too_large",
            Self::InvalidExpectedLength => "invalid_expected_length",
            Self::TruncatedBody => "truncated_body",
            Self::DecompressFailed => "decompress_failed",
            Self::LengthMismatch => "length_mismatch",
            Self::OutputTooLarge => "output_too_large",
            Self::TrailingBytes => "trailing_bytes",
            Self::EncoderUnavailable => "encoder_unavailable",
            Self::UnsupportedVersion => "unsupported_version",
            Self::InvalidTransform => "invalid_transform",
        }
    }
}

/// Codec failure carrying a stable category and a human-readable detail.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CompactError {
    kind: ErrorKind,
    message: String,
}

impl CompactError {
    pub fn new(kind: ErrorKind, message: impl Into<String>) -> Self {
        Self {
            kind,
            message: message.into(),
        }
    }

    /// Stable error category.
    pub fn kind(&self) -> ErrorKind {
        self.kind
    }

    /// Stable snake_case label for the category.
    pub fn kind_label(&self) -> &'static str {
        self.kind.kind_label()
    }

    pub fn message(&self) -> &str {
        &self.message
    }
}

impl fmt::Display for CompactError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(formatter, "{}: {}", self.kind.kind_label(), self.message)
    }
}

impl std::error::Error for CompactError {}

pub type Result<T> = std::result::Result<T, CompactError>;

pub(crate) fn error<T>(kind: ErrorKind, message: impl Into<String>) -> Result<T> {
    Err(CompactError::new(kind, message))
}
