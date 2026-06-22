use std::sync::{Arc, Mutex};

use crate::cache::TempOpKind;

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct TempConcurrencySnapshot {
    pub peak_in_flight: usize,
    pub peak_flush_in_flight: usize,
    pub peak_snapshot_write_in_flight: usize,
    pub peak_live: usize,
    pub snapshot_write_completions: usize,
    pub flush_completions: usize,
}

#[derive(Debug, Default)]
struct TempConcurrencyState {
    peak_in_flight: usize,
    peak_flush_in_flight: usize,
    peak_snapshot_write_in_flight: usize,
    peak_live: usize,
    snapshot_write_completions: usize,
    flush_completions: usize,
}

#[derive(Debug, Clone)]
pub(crate) struct TempConcurrencyRecorder {
    inner: Arc<Mutex<TempConcurrencyState>>,
}

impl Default for TempConcurrencyRecorder {
    fn default() -> Self {
        Self {
            inner: Arc::new(Mutex::new(TempConcurrencyState::default())),
        }
    }
}

impl TempConcurrencyRecorder {
    pub(crate) fn record_in_flight(&self, count: usize) {
        let mut state = self.inner.lock().unwrap();
        if count > state.peak_in_flight {
            state.peak_in_flight = count;
        }
    }

    pub(crate) fn record_flush_in_flight(&self, count: usize) {
        let mut state = self.inner.lock().unwrap();
        if count > state.peak_flush_in_flight {
            state.peak_flush_in_flight = count;
        }
    }

    pub(crate) fn record_snapshot_write_in_flight(&self, count: usize) {
        let mut state = self.inner.lock().unwrap();
        if count > state.peak_snapshot_write_in_flight {
            state.peak_snapshot_write_in_flight = count;
        }
    }

    pub(crate) fn record_live(&self, count: usize) {
        let mut state = self.inner.lock().unwrap();
        if count > state.peak_live {
            state.peak_live = count;
        }
    }

    pub(crate) fn record_completion(&self, kind: TempOpKind) {
        let mut state = self.inner.lock().unwrap();
        match kind {
            TempOpKind::SnapshotWrite => state.snapshot_write_completions += 1,
            TempOpKind::Flush => state.flush_completions += 1,
            TempOpKind::Delete => {}
        }
    }

    pub(crate) fn snapshot(&self) -> TempConcurrencySnapshot {
        let state = self.inner.lock().unwrap();
        TempConcurrencySnapshot {
            peak_in_flight: state.peak_in_flight,
            peak_flush_in_flight: state.peak_flush_in_flight,
            peak_snapshot_write_in_flight: state.peak_snapshot_write_in_flight,
            peak_live: state.peak_live,
            snapshot_write_completions: state.snapshot_write_completions,
            flush_completions: state.flush_completions,
        }
    }

    pub(crate) fn reset(&self) {
        let mut state = self.inner.lock().unwrap();
        *state = TempConcurrencyState::default();
    }
}
