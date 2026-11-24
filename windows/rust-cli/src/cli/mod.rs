mod host;
mod shell;

pub fn run_shell() -> Result<(), String> {
    shell::run_shell()
}
