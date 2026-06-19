use serde::Serialize;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BrowserImportPreviewResolvedItemData {
    pub source_uri: String,
    pub entry_url: String,
    pub display_name: String,
    pub server_addr: String,
    pub claim_code: String,
    pub consume_url: String,
    pub received_at_ms: u64,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct BrowserImportPreviewStackItem {
    pub preview_id: u64,
    pub source_uri: String,
    pub entry_url: String,
    pub display_name: String,
    pub server_addr: String,
    pub claim_code: String,
    pub consume_url: String,
    pub received_at_ms: u64,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct BrowserImportPreviewStackSnapshot {
    pub entries: Vec<BrowserImportPreviewStackItem>,
}

impl BrowserImportPreviewStackSnapshot {
    pub fn empty() -> Self {
        Self {
            entries: Vec::new(),
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum DismissBrowserImportPreviewError {
    EmptyStack,
    PreviewNotFound {
        preview_id: u64,
    },
    PreviewNotTop {
        preview_id: u64,
        top_preview_id: u64,
    },
}

#[derive(Debug, Default)]
pub struct BrowserImportPreviewState {
    next_activation_sequence: u64,
    next_preview_id: u64,
    resolved_entries: Vec<ResolvedBrowserImportPreviewEntry>,
}

#[derive(Debug)]
struct ResolvedBrowserImportPreviewEntry {
    activation_sequence: u64,
    item: BrowserImportPreviewStackItem,
}

impl BrowserImportPreviewState {
    pub fn reserve_activation_sequence(&mut self) -> u64 {
        let sequence = self.next_activation_sequence;
        self.next_activation_sequence = self.next_activation_sequence.saturating_add(1);
        sequence
    }

    pub fn insert_resolved(
        &mut self,
        activation_sequence: u64,
        preview: BrowserImportPreviewResolvedItemData,
    ) {
        let preview_id = self.next_preview_id;
        self.next_preview_id = self.next_preview_id.saturating_add(1);
        let item = BrowserImportPreviewStackItem {
            preview_id,
            source_uri: preview.source_uri,
            entry_url: preview.entry_url,
            display_name: preview.display_name,
            server_addr: preview.server_addr,
            claim_code: preview.claim_code,
            consume_url: preview.consume_url,
            received_at_ms: preview.received_at_ms,
        };
        let insert_at = self
            .resolved_entries
            .iter()
            .position(|entry| entry.activation_sequence > activation_sequence)
            .unwrap_or(self.resolved_entries.len());
        self.resolved_entries.insert(
            insert_at,
            ResolvedBrowserImportPreviewEntry {
                activation_sequence,
                item,
            },
        );
    }

    pub fn dismiss_top(&mut self, preview_id: u64) -> Result<(), DismissBrowserImportPreviewError> {
        let Some(top_entry) = self.resolved_entries.last() else {
            return Err(DismissBrowserImportPreviewError::EmptyStack);
        };
        if top_entry.item.preview_id != preview_id {
            if self
                .resolved_entries
                .iter()
                .any(|entry| entry.item.preview_id == preview_id)
            {
                return Err(DismissBrowserImportPreviewError::PreviewNotTop {
                    preview_id,
                    top_preview_id: top_entry.item.preview_id,
                });
            }
            return Err(DismissBrowserImportPreviewError::PreviewNotFound { preview_id });
        }

        self.resolved_entries.pop();
        Ok(())
    }

    pub fn snapshot(&self) -> BrowserImportPreviewStackSnapshot {
        BrowserImportPreviewStackSnapshot {
            entries: self
                .resolved_entries
                .iter()
                .map(|entry| entry.item.clone())
                .collect(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::BrowserImportPreviewResolvedItemData;
    use super::BrowserImportPreviewState;
    use super::DismissBrowserImportPreviewError;

    fn build_preview(label: &str) -> BrowserImportPreviewResolvedItemData {
        BrowserImportPreviewResolvedItemData {
            source_uri: format!("yumedisk://{}", label),
            entry_url: format!("http://127.0.0.1/entry?token={}", label),
            display_name: label.to_string(),
            server_addr: "127.0.0.1:9736".to_string(),
            claim_code: format!("claim-{}", label),
            consume_url: format!("http://127.0.0.1/consume?token={}", label),
            received_at_ms: 1,
        }
    }

    #[test]
    fn preserves_activation_order_when_resolved_out_of_order() {
        let mut state = BrowserImportPreviewState::default();
        let seq_a = state.reserve_activation_sequence();
        let seq_b = state.reserve_activation_sequence();

        state.insert_resolved(seq_b, build_preview("b"));
        state.insert_resolved(seq_a, build_preview("a"));

        let snapshot = state.snapshot();
        assert_eq!(snapshot.entries.len(), 2);
        assert_eq!(snapshot.entries[0].display_name, "a");
        assert_eq!(snapshot.entries[1].display_name, "b");
    }

    #[test]
    fn dismiss_requires_current_top_preview() {
        let mut state = BrowserImportPreviewState::default();
        let seq_a = state.reserve_activation_sequence();
        let seq_b = state.reserve_activation_sequence();

        state.insert_resolved(seq_a, build_preview("a"));
        state.insert_resolved(seq_b, build_preview("b"));

        let snapshot = state.snapshot();
        let bottom_id = snapshot.entries[0].preview_id;
        let top_id = snapshot.entries[1].preview_id;

        let error = state
            .dismiss_top(bottom_id)
            .expect_err("bottom preview should not be dismissible");
        assert_eq!(
            error,
            DismissBrowserImportPreviewError::PreviewNotTop {
                preview_id: bottom_id,
                top_preview_id: top_id,
            }
        );

        state
            .dismiss_top(top_id)
            .expect("top preview should be dismissible");
        let snapshot = state.snapshot();
        assert_eq!(snapshot.entries.len(), 1);
        assert_eq!(snapshot.entries[0].display_name, "a");
    }
}
