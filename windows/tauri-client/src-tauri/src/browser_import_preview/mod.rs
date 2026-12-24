//! Browser import preview queue and confirm/dismiss flow.
//!
//! The protocol router resolves an HTTP entry endpoint and hands the entry URL to
//! this module; a preview stages the candidate network disk until the user
//! explicitly confirms or cancels it.

mod confirm;
mod dismiss;
mod dto;
mod prepare;
mod presentation;
mod support;

#[cfg(test)]
mod tests;

pub use self::confirm::confirm_preview;
pub use self::dismiss::dismiss_preview;
pub use self::prepare::accept_import_activation;
pub use self::presentation::emit_visible_preview_stack_if_needed;

pub const BROWSER_IMPORT_PREVIEW_STACK_CHANGED_EVENT: &str = "browser-import-preview-stack-changed";
