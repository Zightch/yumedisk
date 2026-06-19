mod host;
mod local;
mod shell;

pub fn run_shell() -> Result<(), String> {
    shell::run_shell()
}
