use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use thiserror::Error;

use crate::ClockCalibration;
use crate::SessionId;

static NEXT_SESSION_NONCE: AtomicU64 = AtomicU64::new(1);

pub(crate) struct SessionMetadata {
    pub(crate) session_id: SessionId,
    pub(crate) generation: u64,
    pub(crate) directory_name: String,
    pub(crate) started_utc_unix_ns: i64,
    pub(crate) clock: ClockCalibration,
}

pub(crate) fn capture_session_metadata(
    generation: u64,
) -> Result<SessionMetadata, SessionMetadataError> {
    let started_utc_unix_ns = utc_unix_ns()?;
    let (monotonic_ticks, frequency_hz) = monotonic_clock()?;
    let nonce = NEXT_SESSION_NONCE.fetch_add(1, Ordering::Relaxed);
    if nonce == u64::MAX {
        return Err(SessionMetadataError::IdentityExhausted);
    }

    let process = u64::from(std::process::id());
    let high =
        (started_utc_unix_ns as u64) ^ monotonic_ticks.rotate_left(17) ^ generation.rotate_left(41);
    let low = nonce ^ (process << 32) ^ monotonic_ticks.rotate_right(11);
    let mut session_id = SessionId::new(high, low);
    if session_id.as_u128() == 0 {
        session_id = SessionId::new(generation, nonce.max(1));
    }

    let clock = ClockCalibration::new(frequency_hz, monotonic_ticks, started_utc_unix_ns);
    let directory_name = format!("{}-{session_id}", local_timestamp_label()?);
    Ok(SessionMetadata {
        session_id,
        generation,
        directory_name,
        started_utc_unix_ns,
        clock,
    })
}

fn utc_unix_ns() -> Result<i64, SessionMetadataError> {
    let elapsed = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|_| SessionMetadataError::ClockBeforeUnixEpoch)?;
    i64::try_from(elapsed.as_nanos()).map_err(|_| SessionMetadataError::UtcTimestampOverflow)
}

#[cfg(windows)]
fn monotonic_clock() -> Result<(u64, u64), SessionMetadataError> {
    let mut ticks = 0_i64;
    let mut frequency = 0_i64;
    // SAFETY: both Windows calls receive valid writable pointers for the duration of the call.
    let (counter_ok, frequency_ok) = unsafe {
        (
            QueryPerformanceCounter(&mut ticks),
            QueryPerformanceFrequency(&mut frequency),
        )
    };
    if counter_ok == 0 || frequency_ok == 0 || ticks < 0 || frequency <= 0 {
        return Err(SessionMetadataError::MonotonicClockUnavailable);
    }
    Ok((ticks as u64, frequency as u64))
}

#[cfg(windows)]
pub(crate) fn current_monotonic_ticks() -> u64 {
    let mut ticks = 0_i64;
    // SAFETY: QueryPerformanceCounter receives a valid writable pointer for this call.
    let succeeded = unsafe { QueryPerformanceCounter(&mut ticks) };
    if succeeded == 0 || ticks < 0 {
        0
    } else {
        ticks as u64
    }
}

#[cfg(windows)]
pub(crate) fn current_thread_id() -> u32 {
    // SAFETY: GetCurrentThreadId has no preconditions and returns the calling OS thread id.
    unsafe { GetCurrentThreadId() }
}

#[cfg(not(windows))]
pub(crate) fn current_thread_id() -> u32 {
    0
}

#[cfg(not(windows))]
pub(crate) fn current_monotonic_ticks() -> u64 {
    monotonic_clock().map(|(ticks, _)| ticks).unwrap_or(0)
}

#[cfg(not(windows))]
fn monotonic_clock() -> Result<(u64, u64), SessionMetadataError> {
    use std::sync::OnceLock;
    use std::time::Instant;

    static ORIGIN: OnceLock<Instant> = OnceLock::new();
    let ticks = ORIGIN.get_or_init(Instant::now).elapsed().as_nanos();
    let ticks = u64::try_from(ticks).map_err(|_| SessionMetadataError::MonotonicClockOverflow)?;
    Ok((ticks, 1_000_000_000))
}

#[cfg(windows)]
fn local_timestamp_label() -> Result<String, SessionMetadataError> {
    let mut local = WindowsSystemTime::default();
    // SAFETY: GetLocalTime always initializes the provided SYSTEMTIME-compatible structure.
    unsafe { GetLocalTime(&mut local) };
    if local.year == 0
        || !(1..=12).contains(&local.month)
        || !(1..=31).contains(&local.day)
        || local.hour > 23
        || local.minute > 59
        || local.second > 60
    {
        return Err(SessionMetadataError::LocalClockUnavailable);
    }
    Ok(format!(
        "{:04}{:02}{:02}-{:02}{:02}{:02}",
        local.year, local.month, local.day, local.hour, local.minute, local.second
    ))
}

#[cfg(not(windows))]
fn local_timestamp_label() -> Result<String, SessionMetadataError> {
    let seconds = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|_| SessionMetadataError::ClockBeforeUnixEpoch)?
        .as_secs();
    let days =
        i64::try_from(seconds / 86_400).map_err(|_| SessionMetadataError::UtcTimestampOverflow)?;
    let seconds_of_day = seconds % 86_400;
    let (year, month, day) = civil_date_from_unix_days(days);
    Ok(format!(
        "{year:04}{month:02}{day:02}-{:02}{:02}{:02}",
        seconds_of_day / 3_600,
        (seconds_of_day % 3_600) / 60,
        seconds_of_day % 60
    ))
}

#[cfg(not(windows))]
fn civil_date_from_unix_days(days: i64) -> (i64, u64, u64) {
    let shifted = days + 719_468;
    let era = if shifted >= 0 {
        shifted
    } else {
        shifted - 146_096
    } / 146_097;
    let day_of_era = shifted - era * 146_097;
    let year_of_era =
        (day_of_era - day_of_era / 1_460 + day_of_era / 36_524 - day_of_era / 146_096) / 365;
    let mut year = year_of_era + era * 400;
    let day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    let month_prime = (5 * day_of_year + 2) / 153;
    let day = day_of_year - (153 * month_prime + 2) / 5 + 1;
    let month = month_prime + if month_prime < 10 { 3 } else { -9 };
    year += i64::from(month <= 2);
    (year, month as u64, day as u64)
}

#[cfg(windows)]
#[repr(C)]
#[derive(Default)]
struct WindowsSystemTime {
    year: u16,
    month: u16,
    day_of_week: u16,
    day: u16,
    hour: u16,
    minute: u16,
    second: u16,
    milliseconds: u16,
}

#[cfg(windows)]
#[link(name = "Kernel32")]
unsafe extern "system" {
    fn QueryPerformanceCounter(performance_count: *mut i64) -> i32;
    fn QueryPerformanceFrequency(frequency: *mut i64) -> i32;
    fn GetLocalTime(system_time: *mut WindowsSystemTime);
    fn GetCurrentThreadId() -> u32;
}

#[derive(Debug, Error)]
pub(crate) enum SessionMetadataError {
    #[error("system clock is before the Unix epoch")]
    ClockBeforeUnixEpoch,
    #[error("UTC timestamp does not fit in the YDDR manifest")]
    UtcTimestampOverflow,
    #[error("monotonic clock is unavailable")]
    MonotonicClockUnavailable,
    #[cfg(not(windows))]
    #[error("monotonic clock value overflowed")]
    MonotonicClockOverflow,
    #[error("local clock is unavailable")]
    LocalClockUnavailable,
    #[error("YDDR session identity space is exhausted")]
    IdentityExhausted,
}
