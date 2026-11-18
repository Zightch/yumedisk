//! Local disk service: create, mount, eject, update and query disks.

mod activity;
mod create;
mod dto;
mod eject;
mod mount;
mod query;
mod update;

#[cfg(test)]
mod tests;

pub use self::activity::has_unflushed_writes;
pub use self::activity::is_write_busy;
pub use self::create::create_file_disk;
pub use self::create::create_memory_disk;
pub use self::create::create_new_file_disk;
pub use self::create::pick_new_raw_file_path;
pub use self::create::pick_raw_file_path;
pub use self::dto::*;
pub use self::eject::is_target_present;
pub use self::mount::eject_local_disk;
pub use self::mount::mount_local_disk;
pub use self::mount::prepare_deleted_local_runtime;
pub use self::query::query_home_disk_list;
pub use self::query::query_managed_disks;
pub use self::update::update_disk;
