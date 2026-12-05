use std::path::Path;
use std::path::PathBuf;
use std::time::Duration;

use super::BudgetRegistryStatus;
use super::DiagnosticSessionInfo;
use super::IncidentCoordinatorStatus;
use super::RecorderConfig;
use super::RecorderMetricsSnapshot;
use super::error::DiagnosticFailure;

pub(crate) const DEFAULT_LIFECYCLE_TIMEOUT: Duration = Duration::from_secs(5);
pub(crate) const MAX_LIFECYCLE_TIMEOUT: Duration = Duration::from_secs(5 * 60);

#[derive(Debug, Clone)]
pub struct DiagnosticManagerConfig {
    pub(crate) root_directory: PathBuf,
    pub(crate) component: String,
    pub(crate) lifecycle_timeout: Duration,
    pub(crate) recorder: RecorderConfig,
}

impl DiagnosticManagerConfig {
    pub fn new(root_directory: impl Into<PathBuf>, component: impl Into<String>) -> Self {
        Self {
            root_directory: root_directory.into(),
            component: component.into(),
            lifecycle_timeout: DEFAULT_LIFECYCLE_TIMEOUT,
            recorder: RecorderConfig::default(),
        }
    }

    pub fn with_lifecycle_timeout(mut self, timeout: Duration) -> Self {
        self.lifecycle_timeout = timeout;
        self
    }

    pub fn with_recorder_config(mut self, recorder: RecorderConfig) -> Self {
        self.recorder = recorder;
        self
    }

    pub fn root_directory(&self) -> &Path {
        &self.root_directory
    }

    pub fn component(&self) -> &str {
        &self.component
    }

    pub fn lifecycle_timeout(&self) -> Duration {
        self.lifecycle_timeout
    }

    pub fn recorder_config(&self) -> &RecorderConfig {
        &self.recorder
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DiagnosticState {
    Stopped,
    Starting,
    Running,
    Stopping,
    Failed,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DiagnosticProviderState {
    Unavailable,
    Stopped,
    Starting,
    Running,
    Stopping,
    Failed,
    Shutdown,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiagnosticProviderStatus {
    pub name: String,
    pub state: DiagnosticProviderState,
    pub last_error: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DiagnosticFailureStage {
    SessionPrepare,
    ProviderStart,
    HubActivation,
    ProviderStop,
    RecorderDrain,
    CollectorStart,
    CollectorStop,
    StoreFinish,
    ProviderShutdown,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiagnosticStatus {
    pub state: DiagnosticState,
    pub generation: u64,
    pub session: Option<DiagnosticSessionInfo>,
    pub providers: Vec<DiagnosticProviderStatus>,
    pub recorder: Option<RecorderMetricsSnapshot>,
    pub incidents: IncidentCoordinatorStatus,
    pub budget: BudgetRegistryStatus,
    pub failure: Option<DiagnosticFailure>,
    pub shutdown_requested: bool,
}
