pub mod cli;
mod diagnostics;
mod network;
mod startup;

pub use network::NetworkCacheDefaults;
pub use network::NetworkMedia;

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = std::ffi::OsString>,
{
    startup::run_from_env(args)
}
