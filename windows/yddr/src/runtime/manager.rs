use std::collections::HashSet;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use thiserror::Error;

use super::CollectorFinalization;
use super::CollectorHandle;
use super::CollectorStopError;
use super::DiagnosticHub;
use super::DiagnosticProvider;
use super::DiagnosticProviderAvailability;
use super::DiagnosticSessionHandle;
use super::DiagnosticSessionInfo;
use super::IncidentActivationRegistration;
use super::IncidentCoordinatorStatus;
use super::ProviderSession;
use super::RecorderConfig;
use super::RecorderMetricsSnapshot;
use super::SessionGate;
use super::create_recorder;
use super::metadata::capture_session_metadata;
use super::process_hub_arc;
use super::provider::call_provider_availability;
use super::provider::call_provider_shutdown;
use super::provider::call_provider_start;
use super::provider::call_provider_stop;
use super::spawn_collector;
use super::transition::TransitionGate;
use crate::ManifestProviderStatus;
use crate::SessionConfig;
use crate::SessionStore;

const DEFAULT_LIFECYCLE_TIMEOUT: Duration = Duration::from_secs(5);
const MAX_LIFECYCLE_TIMEOUT: Duration = Duration::from_secs(5 * 60);

static PROCESS_MANAGER: OnceLock<DiagnosticSessionManager> = OnceLock::new();

#[derive(Debug, Clone)]
pub struct DiagnosticManagerConfig {
    root_directory: PathBuf,
    component: String,
    lifecycle_timeout: Duration,
    recorder: RecorderConfig,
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

#[derive(Debug, Clone, Error, PartialEq, Eq)]
#[error("YDDR {stage:?} failed: {message}")]
pub struct DiagnosticFailure {
    pub stage: DiagnosticFailureStage,
    pub message: String,
}

impl DiagnosticFailure {
    fn new(stage: DiagnosticFailureStage, message: impl Into<String>) -> Self {
        Self {
            stage,
            message: message.into(),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiagnosticStatus {
    pub state: DiagnosticState,
    pub generation: u64,
    pub session: Option<DiagnosticSessionInfo>,
    pub providers: Vec<DiagnosticProviderStatus>,
    pub recorder: Option<RecorderMetricsSnapshot>,
    pub incidents: IncidentCoordinatorStatus,
    pub failure: Option<DiagnosticFailure>,
    pub shutdown_requested: bool,
}

#[derive(Debug, Error)]
pub enum SessionControlError {
    #[error("YDDR process diagnostics are shutting down")]
    ShuttingDown,
    #[error("YDDR lifecycle transition did not become available before its deadline")]
    TransitionTimedOut,
    #[error("the previous YDDR session still requires cleanup")]
    CleanupRequired,
    #[error(transparent)]
    Failed(#[from] DiagnosticFailure),
}

#[derive(Debug, Error)]
pub enum InstallProcessManagerError {
    #[error("invalid YDDR process manager configuration: {0}")]
    InvalidConfiguration(String),
    #[error("the process YDDR session manager is already installed")]
    AlreadyInstalled,
}

pub struct DiagnosticSessionManager {
    config: DiagnosticManagerConfig,
    providers: Vec<Arc<dyn DiagnosticProvider>>,
    hub: Arc<DiagnosticHub>,
    transition: TransitionGate,
    state: Mutex<ManagerState>,
    shutdown_requested: AtomicBool,
}

impl DiagnosticSessionManager {
    pub(crate) fn build(
        mut config: DiagnosticManagerConfig,
        external_providers: Vec<Arc<dyn DiagnosticProvider>>,
        hub: Arc<DiagnosticHub>,
    ) -> Result<Self, InstallProcessManagerError> {
        validate_component(&config.component)?;
        if config.root_directory.as_os_str().is_empty() {
            return Err(InstallProcessManagerError::InvalidConfiguration(
                "log root must not be empty".to_string(),
            ));
        }
        if !config.root_directory.is_absolute() {
            config.root_directory = std::env::current_dir()
                .map_err(|error| {
                    InstallProcessManagerError::InvalidConfiguration(format!(
                        "cannot resolve relative log root: {error}"
                    ))
                })?
                .join(&config.root_directory);
        }
        if config.lifecycle_timeout.is_zero() || config.lifecycle_timeout > MAX_LIFECYCLE_TIMEOUT {
            return Err(InstallProcessManagerError::InvalidConfiguration(format!(
                "lifecycle timeout must be within 1ns..={}s",
                MAX_LIFECYCLE_TIMEOUT.as_secs()
            )));
        }
        config.recorder.validate().map_err(|error| {
            InstallProcessManagerError::InvalidConfiguration(format!(
                "invalid recorder configuration: {error}"
            ))
        })?;

        let incident_provider: Arc<dyn DiagnosticProvider> = hub.incident_coordinator();
        let mut providers = Vec::with_capacity(external_providers.len() + 1);
        providers.push(incident_provider);
        providers.extend(external_providers);

        let mut provider_names = HashSet::new();
        for provider in &providers {
            let name = provider.name();
            validate_provider_name(name)?;
            if !provider_names.insert(name) {
                return Err(InstallProcessManagerError::InvalidConfiguration(format!(
                    "duplicate provider name: {name}"
                )));
            }
        }

        let provider_statuses = providers
            .iter()
            .map(|provider| initial_provider_status(provider.as_ref()))
            .collect();
        let incident_status = hub.incident_status();
        Ok(Self {
            config,
            providers,
            hub,
            transition: TransitionGate::default(),
            state: Mutex::new(ManagerState {
                next_generation: 0,
                status: DiagnosticStatus {
                    state: DiagnosticState::Stopped,
                    generation: 0,
                    session: None,
                    providers: provider_statuses,
                    recorder: None,
                    incidents: incident_status,
                    failure: None,
                    shutdown_requested: false,
                },
                resources: None,
            }),
            shutdown_requested: AtomicBool::new(false),
        })
    }

    pub fn status(&self) -> DiagnosticStatus {
        let state = lock_unpoisoned(&self.state);
        let mut status = state.status.clone();
        if let Some(resources) = &state.resources {
            status.recorder = Some(resources.gate.recorder().metrics());
        }
        drop(state);
        status.incidents = self.hub.incident_status();
        status.shutdown_requested = self.shutdown_requested.load(Ordering::Acquire);
        status
    }

    pub fn cleanup_required(&self) -> bool {
        let state = lock_unpoisoned(&self.state);
        state.status.state == DiagnosticState::Failed && state.resources.is_some()
    }

    pub fn start(&self) -> Result<DiagnosticSessionInfo, SessionControlError> {
        let deadline = self.lifecycle_deadline();
        let _transition = self
            .transition
            .acquire_until(deadline)
            .ok_or(SessionControlError::TransitionTimedOut)?;
        if self.shutdown_requested.load(Ordering::Acquire) {
            return Err(SessionControlError::ShuttingDown);
        }

        let generation = {
            let mut state = lock_unpoisoned(&self.state);
            match state.status.state {
                DiagnosticState::Running => {
                    return Ok(state
                        .status
                        .session
                        .clone()
                        .expect("running YDDR session must have session information"));
                }
                DiagnosticState::Failed if state.resources.is_some() => {
                    return Err(SessionControlError::CleanupRequired);
                }
                DiagnosticState::Starting | DiagnosticState::Stopping => {
                    return Err(SessionControlError::TransitionTimedOut);
                }
                DiagnosticState::Stopped | DiagnosticState::Failed => {}
            }

            let generation = state.next_generation.checked_add(1).ok_or_else(|| {
                DiagnosticFailure::new(
                    DiagnosticFailureStage::SessionPrepare,
                    "session generation space is exhausted",
                )
            })?;
            state.next_generation = generation;
            state.status.state = DiagnosticState::Starting;
            state.status.generation = generation;
            state.status.session = None;
            state.status.recorder = None;
            state.status.failure = None;
            reset_provider_statuses(&mut state.status.providers);
            generation
        };

        self.start_under_transition(generation, deadline)
    }

    pub fn stop(&self) -> Result<DiagnosticStatus, SessionControlError> {
        let deadline = self.lifecycle_deadline();
        let _transition = self
            .transition
            .acquire_until(deadline)
            .ok_or(SessionControlError::TransitionTimedOut)?;
        self.stop_under_transition(deadline)
    }

    pub fn stop_with_cleanup_retry(&self) -> Result<DiagnosticStatus, SessionControlError> {
        match self.stop() {
            Ok(status) => Ok(status),
            Err(_) if self.cleanup_required() => self.stop(),
            Err(error) => Err(error),
        }
    }

    pub fn shutdown(&self) -> Result<DiagnosticStatus, SessionControlError> {
        self.shutdown_requested.store(true, Ordering::Release);
        let deadline = self.lifecycle_deadline();
        let _transition = self
            .transition
            .acquire_until(deadline)
            .ok_or(SessionControlError::TransitionTimedOut)?;

        let stop_result = self.stop_under_transition(deadline);
        let mut shutdown_errors = Vec::new();
        let mut shutdown_succeeded = vec![false; self.providers.len()];
        for (index, shutdown_ok) in shutdown_succeeded.iter_mut().enumerate() {
            if Instant::now() >= deadline {
                let message = format!(
                    "provider {} shutdown skipped because the lifecycle deadline expired",
                    self.providers[index].name()
                );
                self.set_provider_status(index, DiagnosticProviderState::Failed, Some(&message));
                shutdown_errors.push(message);
                continue;
            }

            match call_provider_shutdown(self.providers[index].as_ref(), deadline) {
                Ok(()) => {
                    *shutdown_ok = true;
                    self.set_provider_status(index, DiagnosticProviderState::Shutdown, None);
                }
                Err(error) => {
                    let message = format!("provider {}: {error}", self.providers[index].name());
                    self.set_provider_status(
                        index,
                        DiagnosticProviderState::Failed,
                        Some(&message),
                    );
                    shutdown_errors.push(message);
                }
            }
        }

        if !shutdown_errors.is_empty() {
            let failure = DiagnosticFailure::new(
                DiagnosticFailureStage::ProviderShutdown,
                shutdown_errors.join("; "),
            );
            let mut state = lock_unpoisoned(&self.state);
            state.status.state = DiagnosticState::Failed;
            state.status.failure = Some(failure.clone());
            return Err(SessionControlError::Failed(failure));
        }

        match stop_result {
            Ok(_) => {
                let mut state = lock_unpoisoned(&self.state);
                state.status.shutdown_requested = true;
                Ok(state.status.clone())
            }
            Err(original_error) => {
                let has_cleanup_resources = {
                    let mut state = lock_unpoisoned(&self.state);
                    if let Some(resources) = state.resources.as_mut() {
                        resources
                            .started_providers
                            .retain(|index| !shutdown_succeeded[*index]);
                        true
                    } else {
                        false
                    }
                };
                if has_cleanup_resources {
                    self.stop_under_transition(deadline)
                } else {
                    Err(original_error)
                }
            }
        }
    }

    fn start_under_transition(
        &self,
        generation: u64,
        deadline: Instant,
    ) -> Result<DiagnosticSessionInfo, SessionControlError> {
        if Instant::now() >= deadline {
            return self.fail_start_without_resources(DiagnosticFailure::new(
                DiagnosticFailureStage::SessionPrepare,
                "lifecycle deadline expired before session preparation",
            ));
        }

        let metadata = capture_session_metadata(generation).map_err(|error| {
            let failure =
                DiagnosticFailure::new(DiagnosticFailureStage::SessionPrepare, error.to_string());
            self.record_start_failure(failure.clone(), None);
            SessionControlError::Failed(failure)
        })?;
        let expected_directory = self.config.root_directory.join(&metadata.directory_name);
        let info = DiagnosticSessionInfo::from_metadata(metadata, expected_directory);
        {
            let mut state = lock_unpoisoned(&self.state);
            state.status.session = Some(info.clone());
        }

        let session_config = SessionConfig::new(
            info.directory
                .file_name()
                .expect("generated YDDR session path has a file name")
                .to_string_lossy()
                .into_owned(),
            self.config.component.clone(),
            info.session_id,
            info.generation,
            info.started_utc_unix_ns,
            info.clock,
        )
        .with_limits(self.config.recorder.store_limits())
        .with_window_duration(self.config.recorder.window_duration());
        let store = match SessionStore::create(&self.config.root_directory, session_config) {
            Ok(store) => store,
            Err(error) => {
                return self.fail_start_without_resources(DiagnosticFailure::new(
                    DiagnosticFailureStage::SessionPrepare,
                    error.to_string(),
                ));
            }
        };

        let (recorder, receivers) = create_recorder(info.generation, &self.config.recorder);
        let collector = match spawn_collector(
            store,
            Arc::clone(&recorder),
            receivers,
            self.config.recorder.clone(),
        ) {
            Ok(collector) => collector,
            Err(error) => {
                return self.fail_start_without_resources(DiagnosticFailure::new(
                    DiagnosticFailureStage::CollectorStart,
                    error.to_string(),
                ));
            }
        };
        let gate = SessionGate::new(info.clone(), Arc::clone(&recorder));
        let provider_session = ProviderSession::new(
            info.clone(),
            DiagnosticSessionHandle::new(Arc::clone(&gate)),
            Arc::clone(&recorder),
            self.hub.incident_coordinator(),
        );
        let activation_registration =
            provider_session.register_incident_activation_sink(collector.activation_sink());
        let mut resources = SessionResources {
            info: info.clone(),
            gate,
            collector: Some(collector),
            started_providers: Vec::new(),
            _activation_registration: Some(activation_registration),
            activated: false,
        };
        {
            let mut state = lock_unpoisoned(&self.state);
            state.status.recorder = Some(resources.gate.recorder().metrics());
        }

        for index in 0..self.providers.len() {
            if Instant::now() >= deadline {
                let failure = DiagnosticFailure::new(
                    DiagnosticFailureStage::ProviderStart,
                    "lifecycle deadline expired while starting providers",
                );
                return self.rollback_start(resources, failure, deadline);
            }
            if self.shutdown_requested.load(Ordering::Acquire) {
                let failure = DiagnosticFailure::new(
                    DiagnosticFailureStage::ProviderStart,
                    "process shutdown was requested while starting providers",
                );
                return self.rollback_start(resources, failure, deadline);
            }

            match call_provider_availability(self.providers[index].as_ref()) {
                Ok(DiagnosticProviderAvailability::Unavailable) => {
                    self.set_provider_status(index, DiagnosticProviderState::Unavailable, None);
                    continue;
                }
                Ok(DiagnosticProviderAvailability::Available) => {}
                Err(error) => {
                    let message = format!(
                        "provider {} availability check: {error}",
                        self.providers[index].name()
                    );
                    self.set_provider_status(
                        index,
                        DiagnosticProviderState::Failed,
                        Some(&message),
                    );
                    let failure =
                        DiagnosticFailure::new(DiagnosticFailureStage::ProviderStart, message);
                    return self.rollback_start(resources, failure, deadline);
                }
            }

            self.set_provider_status(index, DiagnosticProviderState::Starting, None);
            resources.started_providers.push(index);
            match call_provider_start(
                self.providers[index].as_ref(),
                provider_session.clone(),
                deadline,
            ) {
                Ok(()) => self.set_provider_status(index, DiagnosticProviderState::Running, None),
                Err(error) => {
                    let message = format!("provider {}: {error}", self.providers[index].name());
                    self.set_provider_status(
                        index,
                        DiagnosticProviderState::Failed,
                        Some(&message),
                    );
                    let failure = DiagnosticFailure::new(
                        DiagnosticFailureStage::ProviderStart,
                        message.clone(),
                    );
                    let result = self.rollback_start(resources, failure, deadline);
                    self.set_provider_status(
                        index,
                        DiagnosticProviderState::Failed,
                        Some(&message),
                    );
                    return result;
                }
            }
        }

        if self.shutdown_requested.load(Ordering::Acquire) || Instant::now() >= deadline {
            let failure = DiagnosticFailure::new(
                DiagnosticFailureStage::ProviderStart,
                "session could not become active before its lifecycle deadline",
            );
            return self.rollback_start(resources, failure, deadline);
        }

        let mut state = lock_unpoisoned(&self.state);
        if let Err(error) = self.hub.activate(Arc::clone(&resources.gate)) {
            drop(state);
            let failure =
                DiagnosticFailure::new(DiagnosticFailureStage::HubActivation, error.to_string());
            return self.rollback_start(resources, failure, deadline);
        }
        resources.activated = true;
        state.resources = Some(resources);
        state.status.state = DiagnosticState::Running;
        state.status.session = Some(info.clone());
        state.status.failure = None;
        Ok(info)
    }

    fn stop_under_transition(
        &self,
        deadline: Instant,
    ) -> Result<DiagnosticStatus, SessionControlError> {
        let mut resources = {
            let mut state = lock_unpoisoned(&self.state);
            match state.status.state {
                DiagnosticState::Stopped => return Ok(state.status.clone()),
                DiagnosticState::Failed if state.resources.is_none() => {
                    let failure = state.status.failure.clone().unwrap_or_else(|| {
                        DiagnosticFailure::new(
                            DiagnosticFailureStage::SessionPrepare,
                            "session failed without cleanup resources",
                        )
                    });
                    return Err(SessionControlError::Failed(failure));
                }
                DiagnosticState::Starting => return Err(SessionControlError::TransitionTimedOut),
                DiagnosticState::Stopping => return Err(SessionControlError::TransitionTimedOut),
                DiagnosticState::Running | DiagnosticState::Failed => {}
            }
            state.status.state = DiagnosticState::Stopping;
            state
                .resources
                .take()
                .expect("running or cleanup-pending YDDR session must own resources")
        };

        match self.hub.active_generation() {
            Some(generation) if generation == resources.info.generation => {
                if let Err(error) = self.hub.deactivate(resources.info.generation) {
                    resources.gate.close();
                    let failure = DiagnosticFailure::new(
                        DiagnosticFailureStage::RecorderDrain,
                        error.to_string(),
                    );
                    self.set_failed_status(failure.clone(), Some(resources));
                    return Err(SessionControlError::Failed(failure));
                }
            }
            Some(generation) => {
                resources.gate.close();
                let failure = DiagnosticFailure::new(
                    DiagnosticFailureStage::RecorderDrain,
                    format!(
                        "hub generation {generation} does not match session generation {}",
                        resources.info.generation
                    ),
                );
                self.set_failed_status(failure.clone(), Some(resources));
                return Err(SessionControlError::Failed(failure));
            }
            None => resources.gate.close(),
        }

        let provider_errors = self.stop_started_providers(&mut resources, deadline);
        let drained = resources.gate.wait_for_drain(deadline);
        if !provider_errors.is_empty() || !drained {
            resources.gate.recorder().close();
            let (stage, mut messages) = if provider_errors.is_empty() {
                (DiagnosticFailureStage::RecorderDrain, Vec::new())
            } else {
                (DiagnosticFailureStage::ProviderStop, provider_errors)
            };
            if !drained {
                messages.push("in-flight recorder leases did not drain before the deadline".into());
            }
            let failure = DiagnosticFailure::new(stage, messages.join("; "));
            self.set_failed_status(failure.clone(), Some(resources));
            return Err(SessionControlError::Failed(failure));
        }

        let collector_result = if let Some(collector) = resources.collector.as_mut() {
            if resources.activated {
                collector
                    .finish(self.collector_finalization(), deadline)
                    .map(Some)
            } else {
                collector.abort(deadline).map(|()| None)
            }
        } else if resources.activated {
            Err(CollectorStopError::InvalidTransition)
        } else {
            Ok(None)
        };

        match collector_result {
            Ok(directory) => {
                if let Some(directory) = directory {
                    debug_assert_eq!(directory, resources.info.directory);
                }
                let recorder = resources.gate.recorder().metrics();
                let mut state = lock_unpoisoned(&self.state);
                state.status.state = DiagnosticState::Stopped;
                state.status.session = Some(resources.info);
                state.status.recorder = Some(recorder);
                state.status.failure = None;
                state.resources = None;
                Ok(state.status.clone())
            }
            Err(CollectorStopError::Timeout) => {
                let failure = DiagnosticFailure::new(
                    DiagnosticFailureStage::CollectorStop,
                    "collector did not stop before the lifecycle deadline",
                );
                self.set_failed_status(failure.clone(), Some(resources));
                Err(SessionControlError::Failed(failure))
            }
            Err(CollectorStopError::StoreFinish(message)) => {
                let recorder = resources.gate.recorder().metrics();
                let failure = DiagnosticFailure::new(DiagnosticFailureStage::StoreFinish, message);
                let mut state = lock_unpoisoned(&self.state);
                state.status.state = DiagnosticState::Failed;
                state.status.recorder = Some(recorder);
                state.status.failure = Some(failure.clone());
                state.resources = None;
                Err(SessionControlError::Failed(failure))
            }
            Err(error) => {
                let recorder = resources.gate.recorder().metrics();
                let failure = DiagnosticFailure::new(
                    DiagnosticFailureStage::CollectorStop,
                    error.to_string(),
                );
                let mut state = lock_unpoisoned(&self.state);
                state.status.state = DiagnosticState::Failed;
                state.status.recorder = Some(recorder);
                state.status.failure = Some(failure.clone());
                state.resources = None;
                Err(SessionControlError::Failed(failure))
            }
        }
    }

    fn rollback_start(
        &self,
        mut resources: SessionResources,
        mut failure: DiagnosticFailure,
        deadline: Instant,
    ) -> Result<DiagnosticSessionInfo, SessionControlError> {
        resources.gate.close();
        let mut cleanup_errors = self.stop_started_providers(&mut resources, deadline);
        if let Some(collector) = resources.collector.as_mut() {
            match collector.abort(deadline) {
                Ok(()) => {
                    resources.collector = None;
                }
                Err(CollectorStopError::Timeout) => cleanup_errors
                    .push("collector abort did not complete before the deadline".to_string()),
                Err(error) => {
                    cleanup_errors.push(format!("collector abort failed: {error}"));
                    resources.collector = None;
                }
            }
        }
        if !cleanup_errors.is_empty() {
            failure.message = format!(
                "{}; rollback incomplete: {}",
                failure.message,
                cleanup_errors.join("; ")
            );
            let cleanup_pending =
                !resources.started_providers.is_empty() || resources.collector.is_some();
            self.set_failed_status(
                failure.clone(),
                if cleanup_pending {
                    Some(resources)
                } else {
                    None
                },
            );
        } else {
            drop(resources);
            self.set_failed_status(failure.clone(), None);
        }
        Err(SessionControlError::Failed(failure))
    }

    fn stop_started_providers(
        &self,
        resources: &mut SessionResources,
        deadline: Instant,
    ) -> Vec<String> {
        let mut unresolved = Vec::new();
        let mut errors = Vec::new();
        for index in resources.started_providers.iter().rev().copied() {
            self.set_provider_status(index, DiagnosticProviderState::Stopping, None);
            if Instant::now() >= deadline {
                let message = format!(
                    "provider {} stop skipped because the lifecycle deadline expired",
                    self.providers[index].name()
                );
                self.set_provider_status(index, DiagnosticProviderState::Failed, Some(&message));
                unresolved.push(index);
                errors.push(message);
                continue;
            }

            match call_provider_stop(self.providers[index].as_ref(), deadline) {
                Ok(()) => self.set_provider_status(index, DiagnosticProviderState::Stopped, None),
                Err(error) => {
                    let message = format!("provider {}: {error}", self.providers[index].name());
                    self.set_provider_status(
                        index,
                        DiagnosticProviderState::Failed,
                        Some(&message),
                    );
                    unresolved.push(index);
                    errors.push(message);
                }
            }
        }
        unresolved.sort_unstable();
        resources.started_providers = unresolved;
        errors
    }

    fn fail_start_without_resources<T>(
        &self,
        failure: DiagnosticFailure,
    ) -> Result<T, SessionControlError> {
        self.record_start_failure(failure.clone(), None);
        Err(SessionControlError::Failed(failure))
    }

    fn record_start_failure(
        &self,
        failure: DiagnosticFailure,
        resources: Option<SessionResources>,
    ) {
        self.set_failed_status(failure, resources);
    }

    fn set_failed_status(&self, failure: DiagnosticFailure, resources: Option<SessionResources>) {
        let mut state = lock_unpoisoned(&self.state);
        state.status.state = DiagnosticState::Failed;
        state.status.failure = Some(failure);
        if let Some(resources) = &resources {
            state.status.recorder = Some(resources.gate.recorder().metrics());
        }
        state.resources = resources;
    }

    fn collector_finalization(&self) -> CollectorFinalization {
        let state = lock_unpoisoned(&self.state);
        CollectorFinalization {
            providers: state
                .status
                .providers
                .iter()
                .map(|provider| ManifestProviderStatus {
                    name: provider.name.clone(),
                    state: provider_state_name(provider.state).to_string(),
                    last_error: provider.last_error.clone(),
                })
                .collect(),
        }
    }

    fn set_provider_status(
        &self,
        index: usize,
        provider_state: DiagnosticProviderState,
        error: Option<&str>,
    ) {
        let mut state = lock_unpoisoned(&self.state);
        let status = &mut state.status.providers[index];
        status.state = provider_state;
        status.last_error = error.map(ToOwned::to_owned);
    }

    fn lifecycle_deadline(&self) -> Instant {
        Instant::now()
            .checked_add(self.config.lifecycle_timeout)
            .expect("validated YDDR lifecycle timeout must fit in Instant")
    }

    #[cfg(test)]
    pub(crate) fn isolated(
        config: DiagnosticManagerConfig,
        providers: Vec<Arc<dyn DiagnosticProvider>>,
        hub: Arc<DiagnosticHub>,
    ) -> Result<Self, InstallProcessManagerError> {
        Self::build(config, providers, hub)
    }
}

impl Drop for DiagnosticSessionManager {
    fn drop(&mut self) {
        let state = self
            .state
            .get_mut()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if let Some(resources) = state.resources.take() {
            resources.gate.close();
            if self.hub.active_generation() == Some(resources.info.generation) {
                let _ = self.hub.deactivate(resources.info.generation);
            }
        }
    }
}

pub fn install_process_session_manager(
    config: DiagnosticManagerConfig,
    providers: Vec<Arc<dyn DiagnosticProvider>>,
) -> Result<&'static DiagnosticSessionManager, InstallProcessManagerError> {
    let manager = DiagnosticSessionManager::build(config, providers, process_hub_arc())?;
    PROCESS_MANAGER
        .set(manager)
        .map_err(|_| InstallProcessManagerError::AlreadyInstalled)?;
    Ok(PROCESS_MANAGER
        .get()
        .expect("just installed process YDDR session manager"))
}

pub fn process_session_manager() -> Option<&'static DiagnosticSessionManager> {
    PROCESS_MANAGER.get()
}

struct ManagerState {
    next_generation: u64,
    status: DiagnosticStatus,
    resources: Option<SessionResources>,
}

struct SessionResources {
    info: DiagnosticSessionInfo,
    gate: Arc<SessionGate>,
    collector: Option<CollectorHandle>,
    started_providers: Vec<usize>,
    _activation_registration: Option<IncidentActivationRegistration>,
    activated: bool,
}

fn reset_provider_statuses(statuses: &mut [DiagnosticProviderStatus]) {
    for status in statuses {
        status.state = DiagnosticProviderState::Stopped;
        status.last_error = None;
    }
}

fn provider_state_name(state: DiagnosticProviderState) -> &'static str {
    match state {
        DiagnosticProviderState::Unavailable => "unavailable",
        DiagnosticProviderState::Stopped => "stopped",
        DiagnosticProviderState::Starting => "starting",
        DiagnosticProviderState::Running => "running",
        DiagnosticProviderState::Stopping => "stopping",
        DiagnosticProviderState::Failed => "failed",
        DiagnosticProviderState::Shutdown => "shutdown",
    }
}

fn initial_provider_status(provider: &dyn DiagnosticProvider) -> DiagnosticProviderStatus {
    let (state, last_error) = match call_provider_availability(provider) {
        Ok(DiagnosticProviderAvailability::Available) => (DiagnosticProviderState::Stopped, None),
        Ok(DiagnosticProviderAvailability::Unavailable) => {
            (DiagnosticProviderState::Unavailable, None)
        }
        Err(error) => (DiagnosticProviderState::Failed, Some(error.to_string())),
    };
    DiagnosticProviderStatus {
        name: provider.name().to_string(),
        state,
        last_error,
    }
}

fn validate_component(component: &str) -> Result<(), InstallProcessManagerError> {
    if component.is_empty()
        || component.len() > 64
        || !component
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_'))
    {
        return Err(InstallProcessManagerError::InvalidConfiguration(
            "component must be 1..=64 ASCII alphanumeric, '-' or '_' characters".to_string(),
        ));
    }
    Ok(())
}

fn validate_provider_name(name: &str) -> Result<(), InstallProcessManagerError> {
    if name.is_empty()
        || name.len() > 64
        || !name
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_'))
    {
        return Err(InstallProcessManagerError::InvalidConfiguration(format!(
            "invalid provider name: {name:?}"
        )));
    }
    Ok(())
}

fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}
