use std::fs;
use std::path::PathBuf;
use std::process::ExitCode;
use std::time::Instant;

use compact::bench::{
    BenchConfig, BenchReport, LinkProfile, build_report, compare_reports, generate_corpus,
    link_profiles, load_corpus_dir, run_matrix, run_replay, summarize_policy, write_corpus_dir,
};

const HELP: &str = "\
usage:
  compact-bench run [options]
  compact-bench corpus --out <directory>

run options:
  --out <file>          write the JSON report to a file instead of stdout
  --baseline <file>     compare against a previous report; exit 2 on regression
  --tolerance <ratio>   allowed regression ratio (default 0.02)
  --compare-timing      also compare encode/decode time (noisy; raise --tolerance)
  --warmup <n>          warmup operations per candidate (default 3)
  --iters <n>           timed operations per run (default 10)
  --runs <n>            timed rounds (default 3)
  --corpus-dir <dir>    read <class>-<size>.bin files instead of the built-in corpus
  --links <list>        comma-separated link names (default lan,broadband,mobile,poor)
";

struct RunArgs {
    config: BenchConfig,
    out: Option<PathBuf>,
    baseline: Option<PathBuf>,
    tolerance: f64,
    compare_timing: bool,
    corpus_dir: Option<PathBuf>,
    links: Vec<String>,
}

fn take_value(args: &[String], index: &mut usize, flag: &str) -> Result<String, String> {
    *index += 1;
    args.get(*index)
        .cloned()
        .ok_or_else(|| format!("{flag} needs a value"))
}

fn parse_run_args(args: &[String]) -> Result<RunArgs, String> {
    let mut run = RunArgs {
        config: BenchConfig::default(),
        out: None,
        baseline: None,
        tolerance: 0.02,
        compare_timing: false,
        corpus_dir: None,
        links: Vec::new(),
    };
    let mut index = 0;
    while index < args.len() {
        let flag = args[index].clone();
        match flag.as_str() {
            "--out" => run.out = Some(PathBuf::from(take_value(args, &mut index, &flag)?)),
            "--baseline" => {
                run.baseline = Some(PathBuf::from(take_value(args, &mut index, &flag)?))
            }
            "--tolerance" => {
                run.tolerance = take_value(args, &mut index, &flag)?
                    .parse()
                    .map_err(|_| "--tolerance expects a number".to_string())?
            }
            "--warmup" => {
                run.config.warmup = take_value(args, &mut index, &flag)?
                    .parse()
                    .map_err(|_| "--warmup expects an integer".to_string())?
            }
            "--iters" => {
                run.config.iters = take_value(args, &mut index, &flag)?
                    .parse()
                    .map_err(|_| "--iters expects an integer".to_string())?
            }
            "--runs" => {
                run.config.runs = take_value(args, &mut index, &flag)?
                    .parse()
                    .map_err(|_| "--runs expects an integer".to_string())?
            }
            "--compare-timing" => run.compare_timing = true,
            "--corpus-dir" => {
                run.corpus_dir = Some(PathBuf::from(take_value(args, &mut index, &flag)?))
            }
            "--links" => {
                run.links = take_value(args, &mut index, &flag)?
                    .split(',')
                    .map(str::trim)
                    .filter(|name| !name.is_empty())
                    .map(str::to_string)
                    .collect()
            }
            "-h" | "--help" => return Err(HELP.to_string()),
            other => return Err(format!("unknown argument: {other}")),
        }
        index += 1;
    }
    if run.config.iters == 0 || run.config.runs == 0 {
        return Err("--iters and --runs must be positive".to_string());
    }
    Ok(run)
}

fn resolve_links(names: &[String]) -> Result<Vec<LinkProfile>, String> {
    let all = link_profiles();
    if names.is_empty() {
        return Ok(all);
    }
    names
        .iter()
        .map(|name| {
            all.iter()
                .find(|link| link.name == *name)
                .cloned()
                .ok_or_else(|| format!("unknown link: {name}"))
        })
        .collect()
}

fn print_summary(report: &BenchReport) {
    eprintln!(
        "{:<9} {:<10} {:>7} {:>7} {:>10} {:>10}  fallbacks",
        "profile", "link", "ratio", "oracle", "time_reg", "byte_reg"
    );
    for summary in &report.policy {
        eprintln!(
            "{:<9} {:<10} {:>7.3} {:>7.3} {:>9.2}% {:>9.2}%  {}/{}",
            summary.profile,
            summary.link,
            summary.policy_ratio,
            summary.oracle_ratio,
            summary.time_regret * 100.0,
            summary.byte_regret * 100.0,
            summary.fallbacks,
            summary.samples
        );
    }
}

fn run(args: &[String]) -> Result<bool, String> {
    let run_args = parse_run_args(args)?;
    let links = resolve_links(&run_args.links)?;
    let samples = match &run_args.corpus_dir {
        Some(directory) => load_corpus_dir(directory)
            .map_err(|error| format!("failed to read {}: {error}", directory.display()))?,
        None => generate_corpus(),
    };
    if samples.is_empty() {
        return Err("corpus is empty".to_string());
    }

    let started = Instant::now();
    let measurements = run_matrix(&samples, &run_args.config);
    let policy = summarize_policy(&measurements, &links);
    let replay = run_replay(&measurements, &links);
    let report = build_report(run_args.config.clone(), &measurements, policy, replay);

    let json = serde_json::to_vec_pretty(&report).map_err(|error| error.to_string())?;
    if let Some(path) = &run_args.out {
        fs::write(path, &json)
            .map_err(|error| format!("failed to write {}: {error}", path.display()))?;
        eprintln!(
            "report written to {} in {:?}",
            path.display(),
            started.elapsed()
        );
    } else {
        println!("{}", String::from_utf8_lossy(&json));
    }
    print_summary(&report);

    let mut failed = false;
    if let Some(path) = &run_args.baseline {
        let baseline_bytes = fs::read(path)
            .map_err(|error| format!("failed to read {}: {error}", path.display()))?;
        let baseline: BenchReport = serde_json::from_slice(&baseline_bytes)
            .map_err(|error| format!("invalid baseline {}: {error}", path.display()))?;
        let regressions = compare_reports(
            &report,
            &baseline,
            run_args.tolerance,
            run_args.compare_timing,
        );
        if regressions.is_empty() {
            eprintln!("no regressions against {}", path.display());
        } else {
            failed = true;
            eprintln!(
                "{} regressions against {}:",
                regressions.len(),
                path.display()
            );
            for regression in &regressions {
                eprintln!(
                    "  {}/{} {}: {:.2} -> {:.2} ({:+.2}%)",
                    regression.sample,
                    regression.candidate,
                    regression.metric,
                    regression.baseline,
                    regression.current,
                    regression.change * 100.0
                );
            }
        }
    }
    Ok(failed)
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let command = args.first().map(String::as_str).unwrap_or("run");
    let rest = if args.is_empty() {
        &args[..]
    } else {
        &args[1..]
    };

    let result = match command {
        "run" => {
            if rest
                .iter()
                .any(|argument| argument == "-h" || argument == "--help")
            {
                println!("{HELP}");
                Ok(ExitCode::SUCCESS)
            } else {
                run(rest).map(|failed| {
                    if failed {
                        ExitCode::from(2)
                    } else {
                        ExitCode::SUCCESS
                    }
                })
            }
        }
        "corpus" => {
            let mut out = None;
            let mut error = None;
            let mut index = 0;
            while index < rest.len() {
                if rest[index] == "--out" {
                    index += 1;
                    out = rest.get(index).map(PathBuf::from);
                } else {
                    error = Some(format!("unknown argument: {}", rest[index]));
                    break;
                }
                index += 1;
            }
            match (error, out) {
                (Some(error), _) => Err(error),
                (None, None) => Err("corpus needs --out <directory>".to_string()),
                (None, Some(out)) => write_corpus_dir(&out)
                    .map(|_| ExitCode::SUCCESS)
                    .map_err(|error| format!("failed to write corpus: {error}")),
            }
        }
        "help" | "-h" | "--help" => {
            println!("{HELP}");
            Ok(ExitCode::SUCCESS)
        }
        other => Err(format!("unknown command: {other}")),
    };

    match result {
        Ok(code) => code,
        Err(message) => {
            eprintln!("{message}");
            ExitCode::from(1)
        }
    }
}
