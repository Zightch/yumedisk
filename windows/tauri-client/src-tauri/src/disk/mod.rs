//! Unified disk directory service: own runtime state changes, persistence,
//! rollback, reconciliation, syncing cleanup and auto-mount.

mod activity;
mod auto_mount;
mod backend_runtime;
mod create;
mod deletion;
mod dto;
mod mount;
mod query;
mod reconcile;
mod update;

#[cfg(test)]
mod tests;

pub use self::activity::has_unflushed_writes;
pub use self::auto_mount::run_initial_auto_mount_once;
pub use self::auto_mount::try_auto_mount_locked;
pub use self::auto_mount::AutoMountOutcome;
pub use self::backend_runtime::AppSessionRuntimeEvent;
pub use self::backend_runtime::APP_SESSION_RUNTIME_CHANGED_EVENT;
pub use self::create::commit_network_runtimes;
pub use self::create::create_file_disk;
pub use self::create::create_memory_disk;
pub use self::create::create_new_file_disk;
pub use self::create::pick_new_raw_file_path;
pub use self::create::pick_raw_file_path;
pub use self::create::remove_network_runtimes_and_persist;
pub use self::create::resolve_memory_create_policy;
pub use self::deletion::commit_deleted_disk;
pub use self::deletion::delete_disk;
pub use self::deletion::undo_delete_disk;
pub use self::dto::*;
pub use self::mount::eject_disk;
pub use self::mount::mount_disk;
pub use self::mount::stop_disk_sync;
pub use self::query::query_home_disk_list;
pub use self::update::update_disk;

pub(crate) use self::reconcile::reconcile_locked;

