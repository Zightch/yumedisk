mod diagnostics;
mod driver_lock;
mod network;

pub mod backend;
pub mod generic;
pub mod net_only;
pub mod tests;

pub use network::NetworkMedia;

use std::ffi::OsString;

pub fn run_generic<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    generic::run_from_env(args)
}

pub fn run_tests<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    tests::run_from_env(args)
}

pub fn run_net_only<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    net_only::run_from_env(args)
}
