mod diagnostics;
mod driver_lock;
mod network;

mod backend;
mod generic;
mod net_only;
mod tests;

pub(crate) use network::NetworkMedia;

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
