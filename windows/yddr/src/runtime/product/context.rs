use crate::EventHeader;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct DiagnosticContext {
    diagnostic_generation: u64,
    incident_id: u64,
    operation_id: u64,
    request_id: u64,
    frame_id: u64,
    product_session_id: u64,
    span_id: u64,
    snapshot_id: u64,
}

impl DiagnosticContext {
    pub const fn new() -> Self {
        Self {
            diagnostic_generation: 0,
            incident_id: 0,
            operation_id: 0,
            request_id: 0,
            frame_id: 0,
            product_session_id: 0,
            span_id: 0,
            snapshot_id: 0,
        }
    }

    pub const fn with_incident_id(mut self, incident_id: u64) -> Self {
        self.incident_id = incident_id;
        self
    }

    pub const fn with_operation_id(mut self, operation_id: u64) -> Self {
        self.operation_id = operation_id;
        self
    }

    pub const fn with_request_id(mut self, request_id: u64) -> Self {
        self.request_id = request_id;
        self
    }

    pub const fn with_frame_id(mut self, frame_id: u64) -> Self {
        self.frame_id = frame_id;
        self
    }

    pub const fn with_product_session_id(mut self, product_session_id: u64) -> Self {
        self.product_session_id = product_session_id;
        self
    }

    pub const fn with_span_id(mut self, span_id: u64) -> Self {
        self.span_id = span_id;
        self
    }

    pub const fn with_snapshot_id(mut self, snapshot_id: u64) -> Self {
        self.snapshot_id = snapshot_id;
        self
    }

    pub const fn incident_id(self) -> u64 {
        self.incident_id
    }

    pub const fn operation_id(self) -> u64 {
        self.operation_id
    }

    pub const fn request_id(self) -> u64 {
        self.request_id
    }

    pub const fn frame_id(self) -> u64 {
        self.frame_id
    }

    pub const fn product_session_id(self) -> u64 {
        self.product_session_id
    }

    pub const fn span_id(self) -> u64 {
        self.span_id
    }

    pub const fn snapshot_id(self) -> u64 {
        self.snapshot_id
    }

    pub(crate) const fn with_diagnostic_generation(mut self, generation: u64) -> Self {
        self.diagnostic_generation = generation;
        self
    }

    pub(crate) const fn diagnostic_generation(self) -> u64 {
        self.diagnostic_generation
    }

    pub fn event_header(self, provider_id: u16, event_kind: u16) -> EventHeader {
        let mut header = EventHeader::new(provider_id, event_kind);
        self.apply_to_header(&mut header);
        header
    }

    pub fn apply_to_header(self, header: &mut EventHeader) {
        header.session_generation = self.diagnostic_generation;
        header.incident_id = self.incident_id;
        header.operation_id = self.operation_id;
        header.request_id = self.request_id;
        header.frame_id = self.frame_id;
        header.product_session_id = self.product_session_id;
        header.span_id = self.span_id;
        header.snapshot_id = self.snapshot_id;
    }
}
