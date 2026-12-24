use std::fmt;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum AtIoError {
    InvalidInput(String),
    Unavailable(String),
}

impl fmt::Display for AtIoError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidInput(detail) => write!(f, "invalid input: {detail}"),
            Self::Unavailable(detail) => write!(f, "unavailable: {detail}"),
        }
    }
}
impl std::error::Error for AtIoError {}

/// 底层同步字节 I/O。成功必须完成整个范围；写成功后缓存即可释放该范围。
/// 销毁缓存前，宿主应确保后端能完成或中断尚未返回的操作。
pub trait AtIo: Send + Sync {
    fn read_at(&self, offset: u64, buffer: &mut [u8]) -> Result<(), AtIoError>;

    fn write_at(&self, offset: u64, data: &[u8]) -> Result<(), AtIoError>;
}
