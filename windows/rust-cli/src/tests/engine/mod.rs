//! Permanent backend stress-test engine.
//!
//! A test owns the backend while its worker threads run. Threads never take
//! the shell lock: they share the `Arc<SessionSlot>` captured when the test
//! starts. Shared state is intentionally limited to `is_stop`, atomic
//! counters/timings/progress, one mutex for diagnostic error text, one mutex
//! for join handles, and one lock-free table for hold-disk entries.

mod eject;
mod manager;
mod model;
mod parse;
mod report;
mod runners;

pub(crate) use self::manager::TestManager;
pub(crate) use self::model::TestCommand;
pub(crate) use self::model::TestConfig;
pub(crate) use self::parse::parse_test_command;
pub(crate) use self::report::list_lines;
pub(crate) use self::report::print_tests_help;
