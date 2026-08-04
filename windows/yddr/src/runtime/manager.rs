use std::any::Any;
use std::collections::HashSet;
use std::path::Path;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::Condvar;
use std::sync::Mutex;
use std::sync::OnceLock;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::time::Duration;
use std::time::Instant;

use thiserror::Error;

use super::DiagnosticHub;
use super::DiagnosticProvider;
use super::DiagnosticSessionHandle;
use super::DiagnosticSessionInfo;
use super::ProviderError;
use super::ProviderSession;
use super::SessionGate;
use super::hub::HubTransitionError;
use super::metadata::capture_session_metadata;
use super::process_hub_arc;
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
}

impl DiagnosticManagerConfig {
    pub fn new(root_directory: impl Into<PathBuf>, component: impl Into<String>) -> Self {
        Self {
            root_directory: root_directory.into(),
            component: component.into(),
            lifecycle_timeout: DEFAULT_LIFECYCLE_TIMEOUT,
        }
    }

    pub fn with_lifecycle_timeout(mut self, timeout: Duration) -> Self {
        self.lifecycle_timeout = timeout;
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
    fn build(
        mut config: DiagnosticManagerConfig,
        providers: Vec<Arc<dyn DiagnosticProvider>>,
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
            .map(|provider| DiagnosticProviderStatus {
                name: provider.name().to_string(),
                state: DiagnosticProviderState::Stopped,
                last_error: None,
            })
            .collect();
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
                    failure: None,
                    shutdown_requested: false,
                },
                resources: None,
            }),
            shutdown_requested: AtomicBool::new(false),
        })
    }

    pub fn status(&self) -> DiagnosticStatus {
        let mut status = lock_unpoisoned(&self.state).status.clone();
        status.shutdown_requested = self.shutdown_requested.load(Ordering::Acquire);
        status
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
        );
        let store = match SessionStore::create(&self.config.root_directory, session_config) {
            Ok(store) => store,
            Err(error) => {
                return self.fail_start_without_resources(DiagnosticFailure::new(
                    DiagnosticFailureStage::SessionPrepare,
                    error.to_string(),
                ));
            }
        };

        let gate = SessionGate::new(info.clone());
        let provider_session = ProviderSession::new(
            info.clone(),
            DiagnosticSessionHandle::new(Arc::clone(&gate)),
        );
        let mut resources = SessionResources {
            info: info.clone(),
            gate,
            store: Some(store),
            started_providers: Vec::new(),
        };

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
                    let failure =
                        DiagnosticFailure::new(DiagnosticFailureStage::ProviderStart, message);
                    return self.rollback_start(resources, failure, deadline);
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
            let failure = DiagnosticFailure::new(
                DiagnosticFailureStage::HubActivation,
                describe_hub_error(error),
            );
            return self.rollback_start(resources, failure, deadline);
        }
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
                        describe_hub_error(error),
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

        if Instant::now() >= deadline {
            let failure = DiagnosticFailure::new(
                DiagnosticFailureStage::StoreFinish,
                "lifecycle deadline expired before the session store could be finalized",
            );
            self.set_failed_status(failure.clone(), Some(resources));
            return Err(SessionControlError::Failed(failure));
        }

        let store = resources
            .store
            .take()
            .expect("active YDDR session must own its store");
        match store.finish() {
            Ok(directory) => {
                debug_assert_eq!(directory, resources.info.directory);
                let mut state = lock_unpoisoned(&self.state);
                state.status.state = DiagnosticState::Stopped;
                state.status.session = Some(resources.info);
                state.status.failure = None;
                state.resources = None;
                Ok(state.status.clone())
            }
            Err(error) => {
                let failure =
                    DiagnosticFailure::new(DiagnosticFailureStage::StoreFinish, error.to_string());
                self.set_failed_status(failure.clone(), None);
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
        let cleanup_errors = self.stop_started_providers(&mut resources, deadline);
        if !cleanup_errors.is_empty() {
            failure.message = format!(
                "{}; rollback incomplete: {}",
                failure.message,
                cleanup_errors.join("; ")
            );
            self.set_failed_status(failure.clone(), Some(resources));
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
        state.resources = resources;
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
    store: Option<SessionStore>,
    started_providers: Vec<usize>,
}

#[derive(Default)]
struct TransitionGate {
    busy: Mutex<bool>,
    changed: Condvar,
}

impl TransitionGate {
    fn acquire_until(&self, deadline: Instant) -> Option<TransitionGuard<'_>> {
        let mut busy = lock_unpoisoned(&self.busy);
        while *busy {
            let now = Instant::now();
            if now >= deadline {
                return None;
            }
            let wait = deadline.saturating_duration_since(now);
            let (next_busy, timeout) = self
                .changed
                .wait_timeout(busy, wait)
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            busy = next_busy;
            if timeout.timed_out() && *busy {
                return None;
            }
        }
        *busy = true;
        Some(TransitionGuard { gate: self })
    }
}

struct TransitionGuard<'a> {
    gate: &'a TransitionGate,
}

impl Drop for TransitionGuard<'_> {
    fn drop(&mut self) {
        let mut busy = lock_unpoisoned(&self.gate.busy);
        *busy = false;
        self.gate.changed.notify_all();
    }
}

fn reset_provider_statuses(statuses: &mut [DiagnosticProviderStatus]) {
    for status in statuses {
        status.state = DiagnosticProviderState::Stopped;
        status.last_error = None;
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

fn call_provider_start(
    provider: &dyn DiagnosticProvider,
    session: ProviderSession,
    deadline: Instant,
) -> Result<(), ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        provider.start(session, deadline)
    }))
    .unwrap_or_else(|panic| Err(ProviderError::new(describe_panic(panic))))
}

fn call_provider_stop(
    provider: &dyn DiagnosticProvider,
    deadline: Instant,
) -> Result<(), ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| provider.stop(deadline)))
        .unwrap_or_else(|panic| Err(ProviderError::new(describe_panic(panic))))
}

fn call_provider_shutdown(
    provider: &dyn DiagnosticProvider,
    deadline: Instant,
) -> Result<(), ProviderError> {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| provider.shutdown(deadline)))
        .unwrap_or_else(|panic| Err(ProviderError::new(describe_panic(panic))))
}

fn describe_panic(panic: Box<dyn Any + Send>) -> String {
    if let Some(message) = panic.downcast_ref::<&str>() {
        return format!("provider panicked: {message}");
    }
    if let Some(message) = panic.downcast_ref::<String>() {
        return format!("provider panicked: {message}");
    }
    "provider panicked with a non-string payload".to_string()
}

fn describe_hub_error(error: HubTransitionError) -> String {
    match error {
        HubTransitionError::AlreadyActive => "diagnostic hub already has an active session".into(),
        HubTransitionError::NoActiveSession => {
            "diagnostic hub has no active session to stop".into()
        }
        HubTransitionError::GenerationMismatch { expected, actual } => {
            format!("diagnostic hub generation mismatch: expected={expected}, actual={actual}")
        }
        HubTransitionError::Session(_) => {
            "diagnostic session gate is not in the prepared state".into()
        }
    }
}

fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}
