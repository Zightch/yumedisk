use crate::backend::session_slot::SessionSlot;

pub fn query_component_versions(
    backend: &SessionSlot,
) -> backend_rust::ComponentVersionSnapshot {
    backend.query_component_version_snapshot()
}
