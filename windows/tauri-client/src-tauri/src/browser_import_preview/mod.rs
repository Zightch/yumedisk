//! `yumedisk://` protocol activation and the browser import preview flow.
//!
//! An activation resolves an HTTP entry endpoint into a candidate network disk,
//! stages it as a preview stack entry and only mounts it after explicit
//! confirmation from the user.

mod confirm;
mod dismiss;
mod dto;
mod prepare;
mod presentation;
mod protocol;
mod support;

#[cfg(test)]
mod tests;

pub use self::confirm::confirm_preview;
pub use self::dismiss::dismiss_preview;
pub use self::presentation::emit_visible_preview_stack_if_needed;
pub use self::protocol::handle_protocol_activation;
pub use self::protocol::handle_startup_action;

pub const BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT: &str = "browser-import-preview-stack-changed";
