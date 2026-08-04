use std::fmt;
use std::str::FromStr;

use serde::Deserialize;
use serde::Serialize;
use thiserror::Error;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub struct SessionId {
    high: u64,
    low: u64,
}

impl SessionId {
    pub const fn new(high: u64, low: u64) -> Self {
        Self { high, low }
    }

    pub const fn from_u128(value: u128) -> Self {
        Self {
            high: (value >> 64) as u64,
            low: value as u64,
        }
    }

    pub const fn high(self) -> u64 {
        self.high
    }

    pub const fn low(self) -> u64 {
        self.low
    }

    pub const fn as_u128(self) -> u128 {
        ((self.high as u128) << 64) | self.low as u128
    }
}

impl fmt::Display for SessionId {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(formatter, "{:016x}{:016x}", self.high, self.low)
    }
}

impl FromStr for SessionId {
    type Err = SessionIdParseError;

    fn from_str(value: &str) -> Result<Self, Self::Err> {
        if value.len() != 32 || !value.bytes().all(|byte| byte.is_ascii_hexdigit()) {
            return Err(SessionIdParseError);
        }
        let high = u64::from_str_radix(&value[..16], 16).map_err(|_| SessionIdParseError)?;
        let low = u64::from_str_radix(&value[16..], 16).map_err(|_| SessionIdParseError)?;
        Ok(Self { high, low })
    }
}

#[derive(Debug, Clone, Copy, Error, PartialEq, Eq)]
#[error("invalid YDDR session id")]
pub struct SessionIdParseError;

#[cfg(test)]
mod tests {
    use super::SessionId;

    #[test]
    fn session_id_text_round_trips() {
        let id = SessionId::new(0x0123_4567_89ab_cdef, 0xfedc_ba98_7654_3210);
        let text = id.to_string();
        assert_eq!(text, "0123456789abcdeffedcba9876543210");
        assert_eq!(text.parse::<SessionId>().expect("parse session id"), id);
        assert_eq!(SessionId::from_u128(id.as_u128()), id);
    }

    #[test]
    fn session_id_rejects_non_canonical_text() {
        assert!("1234".parse::<SessionId>().is_err());
        assert!(
            "0123456789abcdeffedcba987654321z"
                .parse::<SessionId>()
                .is_err()
        );
    }
}
