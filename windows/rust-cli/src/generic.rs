mod shell;
mod startup;

use std::ffi::OsString;

pub fn run_from_env<I>(args: I) -> Result<(), String>
where
    I: IntoIterator<Item = OsString>,
{
    startup::run_from_env(args)
}
