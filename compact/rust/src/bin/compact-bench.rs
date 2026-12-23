use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::ExitCode;

use compact::bench::corpus::{default_samples, load_corpus, write_corpus};
use compact::bench::report::{
    BenchConfig, generate_report, parse_links, compare_report,
};

const USAGE: &str = "\
usage:
  compact-bench run [--out <report.json>] [--baseline <baseline.json>]
                    [--tolerance <ratio>] [--compare-timing]
                    [--warmup <n>] [--iters <n>] [--runs <n>]
                    [--links <lan,broadband,mobile,poor>] [--corpus-dir <dir>]
  compact-bench corpus --out <dir>
";

fn main() -> ExitCode {
    match run() {
        Ok(code) => ExitCode::from(code),
        Err(message) => {
            eprintln!("compact-bench: {message}");
            ExitCode::from(1)
        }
    }
}

fn run() -> Result<u8, String> {
    let args: Vec<String> = env::args().skip(1).collect();
    let Some(command) = args.first().map(String::as_str) else {
        eprint!("{USAGE}");
        return Ok(1);
    };
    match command {
        "run" => run_bench(&args[1..]),
        "corpus" => run_corpus(&args[1..]),
        "-h" | "--help" | "help" => {
            print!("{USAGE}");
            Ok(0)
        }
        other => Err(format!("unknown command {other}\n{USAGE}")),
    }
}

#[derive(Default)]
struct RunOptions {
    out: Option<PathBuf>,
    baseline: Option<PathBuf>,
    tolerance: f64,
    compare_timing: bool,
    warmup: usize,
    iters: usize,
    runs: usize,
    links: Option<String>,
    corpus_dir: Option<PathBuf>,
}

fn run_bench(args: &[String]) -> Result<u8, String> {
    let mut options = RunOptions {
        tolerance: 0.02,
        warmup: 3,
        iters: 10,
        runs: 3,
        ..RunOptions::default()
    };
    let mut index = 0;
    while index < args.len() {
        let arg = args[index].as_str();
        index += 1;
        let value = |index: &mut usize, arg: &str| -> Result<String, String> {
            let Some(value) = args.get(*index) else {
                return Err(format!("{arg} needs a value"));
            };
            *index += 1;
            Ok(value.clone())
        };
        match arg {
            "--out" => options.out = Some(PathBuf::from(value(&mut index, arg)?)),
            "--baseline" => options.baseline = Some(PathBuf::from(value(&mut index, arg)?)),
            "--tolerance" => {
                options.tolerance = value(&mut index, arg)?
                    .parse()
                    .map_err(|err| format!("invalid --tolerance: {err}"))?;
            }
            "--compare-timing" => options.compare_timing = true,
            "--warmup" => {
                options.warmup = value(&mut index, arg)?
                    .parse()
                    .map_err(|err| format!("invalid --warmup: {err}"))?;
            }
            "--iters" => {
                options.iters = value(&mut index, arg)?
                    .parse()
                    .map_err(|err| format!("invalid --iters: {err}"))?;
            }
            "--runs" => {
                options.runs = value(&mut index, arg)?
                    .parse()
                    .map_err(|err| format!("invalid --runs: {err}"))?;
            }
            "--links" => options.links = Some(value(&mut index, arg)?),
            "--corpus-dir" => {
                options.corpus_dir = Some(PathBuf::from(value(&mut index, arg)?))
            }
            "-h" | "--help" => {
                print!("{USAGE}");
                return Ok(0);
            }
            other => return Err(format!("unknown option {other}\n{USAGE}")),
        }
    }
    if options.iters == 0 || options.runs == 0 {
        return Err("--iters and --runs must be positive".to_owned());
    }

    let links = parse_links(options.links.as_deref())?;
    let samples = match &options.corpus_dir {
        Some(directory) => load_corpus(directory)
            .map_err(|err| format!("load corpus {}: {err}", directory.display()))?,
        None => default_samples(),
    };
    if samples.is_empty() {
        return Err("corpus is empty".to_owned());
    }
    let config = BenchConfig {
        warmup: options.warmup,
        iters: options.iters,
        runs: options.runs,
    };
    let report = generate_report(&samples, &config, &links);
    let json = serde_json::to_string_pretty(&report)
        .map_err(|err| format!("serialize report: {err}"))?;
    if let Some(out) = &options.out {
        if let Some(parent) = out.parent() {
            if !parent.as_os_str().is_empty() {
                let _ = fs::create_dir_all(parent);
            }
        }
        fs::write(out, &json).map_err(|err| format!("write {}: {err}", out.display()))?;
        println!("report written to {}", out.display());
    } else {
        println!("{json}");
    }

    if let Some(baseline_path) = &options.baseline {
        let bytes = fs::read(baseline_path)
            .map_err(|err| format!("read {}: {err}", baseline_path.display()))?;
        let baseline: compact::bench::report::Report =
            serde_json::from_slice(&bytes).map_err(|err| {
                format!("parse baseline {}: {err}", baseline_path.display())
            })?;
        match compare_report(
            &report,
            &baseline,
            options.tolerance,
            options.compare_timing,
        ) {
            Ok(regressions) if regressions.is_empty() => {
                println!("baseline check passed (tolerance {:.2}%)", options.tolerance * 100.0);
            }
            Ok(regressions) => {
                for regression in &regressions {
                    eprintln!("regression: {regression}");
                }
                eprintln!("{} regression(s) exceed tolerance", regressions.len());
                return Ok(2);
            }
            Err(message) => {
                eprintln!("{message}");
                return Ok(2);
            }
        }
    }
    Ok(0)
}

fn run_corpus(args: &[String]) -> Result<u8, String> {
    let mut out: Option<PathBuf> = None;
    let mut index = 0;
    while index < args.len() {
        match args[index].as_str() {
            "--out" => {
                index += 1;
                let Some(value) = args.get(index) else {
                    return Err("--out needs a directory".to_owned());
                };
                out = Some(PathBuf::from(value));
                index += 1;
            }
            "-h" | "--help" => {
                print!("{USAGE}");
                return Ok(0);
            }
            other => return Err(format!("unknown option {other}\n{USAGE}")),
        }
    }
    let Some(out) = out else {
        return Err("corpus needs --out <dir>".to_owned());
    };
    write_corpus(&out).map_err(|err| format!("write corpus {}: {err}", out.display()))?;
    println!("corpus written to {}", out.display());
    Ok(0)
}
