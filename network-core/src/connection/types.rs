use super::*;

pub(super) const TOKEN_WAKER: Token = Token(0);
pub(super) const TOKEN_SOCKET: Token = Token(1);

const DEFAULT_HEARTBEAT_QUEUE_LIMIT: usize = 4;
const DEFAULT_URGENT_QUEUE_LIMIT: usize = 64;
const DEFAULT_NORMAL_QUEUE_LIMIT: usize = 4096;

#[derive(Debug, Clone, Copy)]
pub(crate) struct QueueLimits {
    pub heartbeat: usize,
    pub urgent: usize,
    pub normal: usize,
}

impl Default for QueueLimits {
    fn default() -> Self {
        Self {
            heartbeat: DEFAULT_HEARTBEAT_QUEUE_LIMIT,
            urgent: DEFAULT_URGENT_QUEUE_LIMIT,
            normal: DEFAULT_NORMAL_QUEUE_LIMIT,
        }
    }
}

pub(super) fn elapsed_micros(now: Instant, then: Instant) -> u64 {
    u64::try_from(now.saturating_duration_since(then).as_micros()).unwrap_or(u64::MAX)
}

pub(super) fn captured_micros() -> u64 {
    static START: std::sync::OnceLock<Instant> = std::sync::OnceLock::new();
    let start = START.get_or_init(Instant::now);
    elapsed_micros(Instant::now(), *start)
}

#[derive(Debug, Clone)]
pub(crate) struct ConnectionConfig {
    pub heartbeat_interval: Duration,
    pub heartbeat_timeout: Duration,
    pub queue_limits: QueueLimits,
    #[cfg(feature = "test-support")]
    pub write_pause: Option<Arc<AtomicBool>>,
    #[cfg(feature = "test-support")]
    pub before_loss_callback_pause: Option<Arc<AtomicBool>>,
}

impl Default for ConnectionConfig {
    fn default() -> Self {
        Self {
            heartbeat_interval: Duration::from_secs(5),
            heartbeat_timeout: Duration::from_secs(15),
            queue_limits: QueueLimits::default(),
            #[cfg(feature = "test-support")]
            write_pause: None,
            #[cfg(feature = "test-support")]
            before_loss_callback_pause: None,
        }
    }
}

pub(crate) trait SessionObserver: Send + Sync {
    fn on_data_changed_notice(&self, generation: u64, owner_id: u64);
    fn on_close_notice(&self, generation: u64, owner_id: u64, reason: SessionCloseReason);
}

pub(crate) trait RequestObserver: Send + Sync {
    fn request_enqueued(&self) {}
    fn response_received(&self) -> Result<(), NetworkClientError>;
}

#[derive(Debug, Clone)]
pub(crate) struct Response {
    pub header: protocol::ProtocolHeader,
    pub body: Vec<u8>,
}

impl Response {
    pub(crate) fn status(&self) -> u16 {
        self.header.status_code
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum Priority {
    Heartbeat = 1,
    Urgent = 2,
    Normal = 3,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ExpectedSession {
    Fixed(u64),
    OpenNew,
}

#[derive(Debug, Clone, Copy)]
pub(crate) struct RequestMetadata {
    pub offset: u64,
    pub length: u64,
}

pub(crate) struct RequestSpec<'a> {
    pub op_code: u8,
    pub session_id: u64,
    pub body: &'a [u8],
    pub priority: Priority,
    pub expected_session: ExpectedSession,
    pub timeout: Option<Duration>,
    pub owner_id: u64,
    pub observer: Option<Arc<dyn RequestObserver>>,
    pub session_observer: Option<Weak<dyn SessionObserver>>,
    pub cancel: Option<&'a AtomicBool>,
    pub metadata: Option<RequestMetadata>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum QueueKind {
    Control,
    Data,
    CloseNotice,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum PendingKind {
    Normal,
    Heartbeat,
}

pub(super) struct QueuedFrame {
    pub(super) frame: Vec<u8>,
    pub(super) priority: Priority,
    pub(super) request_id: Option<u64>,
    pub(super) owner_id: u64,
    pub(super) kind: QueueKind,
    pub(super) completion: Option<SyncSender<()>>,
    pub(super) enqueued_at: Instant,
}

pub(super) struct SendQueues {
    pub(super) closed: bool,
    pub(super) limits: QueueLimits,
    pub(super) heartbeat: VecDeque<QueuedFrame>,
    pub(super) urgent: VecDeque<QueuedFrame>,
    pub(super) normal: VecDeque<QueuedFrame>,
}

impl SendQueues {
    pub(super) fn new(limits: QueueLimits) -> Self {
        Self {
            closed: false,
            limits: QueueLimits {
                heartbeat: limits.heartbeat.max(1),
                urgent: limits.urgent.max(1),
                normal: limits.normal.max(1),
            },
            heartbeat: VecDeque::new(),
            urgent: VecDeque::new(),
            normal: VecDeque::new(),
        }
    }

    pub(super) fn try_enqueue(&mut self, frame: QueuedFrame) -> Result<(), QueuedFrame> {
        if self.closed {
            return Err(frame);
        }
        let (queue, limit) = match frame.priority {
            Priority::Heartbeat => (&mut self.heartbeat, self.limits.heartbeat),
            Priority::Urgent => (&mut self.urgent, self.limits.urgent),
            Priority::Normal => (&mut self.normal, self.limits.normal),
        };
        if queue.len() == limit {
            return Err(frame);
        }
        queue.push_back(frame);
        Ok(())
    }

    pub(super) fn pop_next(&mut self) -> Option<QueuedFrame> {
        if let Some(frame) = self.heartbeat.pop_front() {
            return Some(frame);
        }
        if let Some(frame) = self.urgent.pop_front() {
            return Some(frame);
        }
        self.normal.pop_front()
    }

    pub(super) fn evict_owner(&mut self, owner_id: u64) {
        let retain = |frame: &QueuedFrame| {
            frame.owner_id != owner_id || frame.kind == QueueKind::CloseNotice
        };
        self.heartbeat.retain(retain);
        self.urgent.retain(retain);
        self.normal.retain(retain);
    }

    pub(super) fn remove_request(&mut self, request_id: u64) {
        let retain = |frame: &QueuedFrame| frame.request_id != Some(request_id);
        self.heartbeat.retain(retain);
        self.urgent.retain(retain);
        self.normal.retain(retain);
    }

    pub(super) fn close(&mut self) {
        self.closed = true;
        self.heartbeat.clear();
        self.urgent.clear();
        self.normal.clear();
    }

    pub(super) fn len(&self) -> (usize, usize, usize) {
        (self.heartbeat.len(), self.urgent.len(), self.normal.len())
    }
}

pub(super) struct PendingRequest {
    pub(super) op_code: u8,
    pub(super) expected_session: ExpectedSession,
    pub(super) kind: PendingKind,
    pub(super) completion: Option<SyncSender<Result<Response, NetworkClientError>>>,
    pub(super) observer: Option<Arc<dyn RequestObserver>>,
    pub(super) session_observer: Option<Weak<dyn SessionObserver>>,
    pub(super) owner_id: u64,
    pub(super) submitted_at: Instant,
    pub(super) metadata: Option<RequestMetadata>,
}

pub(super) struct ConnectionState {
    pub(super) pending: HashMap<u64, PendingRequest>,
    pub(super) wire_sessions: HashMap<u64, (u64, Weak<dyn SessionObserver>)>,
    pub(super) auth_grants: HashSet<u64>,
    pub(super) heartbeat_request_id: u64,
    pub(super) heartbeat_sent_at: Option<Instant>,
    pub(super) heartbeat_deadline: Option<Instant>,
    pub(super) last_heartbeat_response_at: Option<Instant>,
}

impl ConnectionState {
    pub(super) fn new() -> Self {
        Self {
            pending: HashMap::new(),
            wire_sessions: HashMap::new(),
            auth_grants: HashSet::new(),
            heartbeat_request_id: 0,
            heartbeat_sent_at: None,
            heartbeat_deadline: None,
            last_heartbeat_response_at: None,
        }
    }
}

pub(super) struct TransportMetrics {
    pub(super) connected: bool,
    pub(super) current_frame_priority: u8,
    pub(super) current_frame_length: u64,
    pub(super) current_frame_sent: u64,
    pub(super) current_frame_started: Option<Instant>,
    pub(super) tls_output_pending: bool,
    pub(super) decoder_buffered_bytes: u64,
    pub(super) driver_state: u8,
    pub(super) last_read_progress: Option<Instant>,
    pub(super) last_write_progress: Option<Instant>,
}

impl TransportMetrics {
    pub(super) fn new(connected: bool) -> Self {
        Self {
            connected,
            current_frame_priority: 0,
            current_frame_length: 0,
            current_frame_sent: 0,
            current_frame_started: None,
            tls_output_pending: false,
            decoder_buffered_bytes: 0,
            driver_state: 0,
            last_read_progress: None,
            last_write_progress: None,
        }
    }
}

pub(super) struct OpenLane {
    pub(super) in_use: Mutex<bool>,
    pub(super) condvar: Condvar,
}

impl OpenLane {
    pub(super) fn new() -> Self {
        Self {
            in_use: Mutex::new(false),
            condvar: Condvar::new(),
        }
    }
}

pub(crate) struct OpenLaneGuard<'a> {
    pub(super) lane: &'a OpenLane,
}

impl Drop for OpenLaneGuard<'_> {
    fn drop(&mut self) {
        let mut in_use = self.lane.in_use.lock().unwrap_or_else(|e| e.into_inner());
        *in_use = false;
        self.lane.condvar.notify_all();
    }
}

pub(super) struct CurrentFrame {
    pub(super) frame: Vec<u8>,
    pub(super) sent: usize,
    pub(super) completion: Option<SyncSender<()>>,
}
