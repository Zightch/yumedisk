use std::env;
use std::path::PathBuf;
use std::process::ExitCode;

use compact::bench::vectors::write_vectors;

const USAGE: &str = "\
usage: compact-vectors [--out <vectors-dir>] [--version <1|2>]
       compact-vectors [--vectors <vectors-dir>] [--version <1|2>]
";

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("compact-vectors: {message}");
            ExitCode::from(1)
        }
    }
}

fn run() -> Result<(), String> {
    let args: Vec<String> = env::args().skip(1).collect();
    let mut out = PathBuf::from("../vectors/v1");
    let mut version: u16 = 1;
    let mut index = 0;
    while index < args.len() {
        let arg = args[index].as_str();
        index += 1;
        match arg {
            "--out" | "--vectors" => {
                let Some(value) = args.get(index) else {
                    return Err(format!("{arg} needs a directory"));
                };
                out = PathBuf::from(value);
                index += 1;
            }
            "--version" => {
                let Some(value) = args.get(index) else {
                    return Err("--version needs 1 or 2".to_owned());
                };
                version = value
                    .parse()
                    .map_err(|err| format!("invalid --version: {err}"))?;
                index += 1;
            }
            "-h" | "--help" => {
                print!("{USAGE}");
                return Ok(());
            }
            other => return Err(format!("unknown option {other}\n{USAGE}")),
        }
    }
    write_vectors(&out, version)?;
    println!("{}", out.display());
    Ok(())
}
