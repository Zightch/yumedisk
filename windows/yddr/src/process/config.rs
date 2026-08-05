use std::time::Duration;

use thiserror::Error;

const MIN_INTERVAL: Duration = Duration::from_millis(10);
const MAX_INTERVAL: Duration = Duration::from_secs(5 * 60);

#[derive(Debug, Clone)]
pub struct ProcessObserverConfig {
    sample_interval: Duration,
    module_interval: Duration,
    unchanged_heartbeat: Duration,
}

impl Default for ProcessObserverConfig {
    fn default() -> Self {
        Self {
            sample_interval: Duration::from_secs(2),
            module_interval: Duration::from_secs(5),
            unchanged_heartbeat: Duration::from_secs(30),
        }
    }
}

impl ProcessObserverConfig {
    pub fn new(
        sample_interval: Duration,
        module_interval: Duration,
        unchanged_heartbeat: Duration,
    ) -> Result<Self, ProcessObserverConfigError> {
        let config = Self {
            sample_interval,
            module_interval,
            unchanged_heartbeat,
        };
        config.validate()?;
        Ok(config)
    }

    pub fn sample_interval(&self) -> Duration {
        self.sample_interval
    }

    pub fn module_interval(&self) -> Duration {
        self.module_interval
    }

    pub fn unchanged_heartbeat(&self) -> Duration {
        self.unchanged_heartbeat
    }

    pub(crate) fn validate(&self) -> Result<(), ProcessObserverConfigError> {
        for (name, interval) in [
            ("sample", self.sample_interval),
            ("module", self.module_interval),
            ("unchanged heartbeat", self.unchanged_heartbeat),
        ] {
            if !(MIN_INTERVAL..=MAX_INTERVAL).contains(&interval) {
                return Err(ProcessObserverConfigError::IntervalOutOfRange {
                    name,
                    minimum: MIN_INTERVAL,
                    maximum: MAX_INTERVAL,
                    actual: interval,
                });
            }
        }
        if self.module_interval < self.sample_interval {
            return Err(ProcessObserverConfigError::ModuleFasterThanSample);
        }
        if self.unchanged_heartbeat < self.sample_interval {
            return Err(ProcessObserverConfigError::HeartbeatFasterThanSample);
        }
        Ok(())
    }
}

#[derive(Debug, Error, PartialEq, Eq)]
pub enum ProcessObserverConfigError {
    #[error("YDDR process {name} interval is outside {minimum:?}..={maximum:?}: {actual:?}")]
    IntervalOutOfRange {
        name: &'static str,
        minimum: Duration,
        maximum: Duration,
        actual: Duration,
    },
    #[error("YDDR process module interval must not be shorter than the resource sample interval")]
    ModuleFasterThanSample,
    #[error("YDDR process heartbeat must not be shorter than the resource sample interval")]
    HeartbeatFasterThanSample,
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use super::ProcessObserverConfig;
    use super::ProcessObserverConfigError;

    #[test]
    fn process_observer_intervals_have_bounded_ordered_semantics() {
        assert!(
            ProcessObserverConfig::new(
                Duration::from_millis(20),
                Duration::from_millis(40),
                Duration::from_millis(60),
            )
            .is_ok()
        );
        assert_eq!(
            ProcessObserverConfig::new(
                Duration::from_millis(20),
                Duration::from_millis(10),
                Duration::from_millis(60),
            )
            .expect_err("module interval"),
            ProcessObserverConfigError::ModuleFasterThanSample
        );
    }
}
