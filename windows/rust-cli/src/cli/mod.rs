mod host;
mod shell;
mod test;

pub fn run_shell() -> Result<(), String> {
    shell::run_shell()
}
