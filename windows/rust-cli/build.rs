use std::env;
use std::fs;
use std::path::Path;
use std::path::PathBuf;
use std::process::Command;

const YDDR_DLL_NAME: &str = "yddr-winapi.dll";

fn main() {
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows") {
        build_and_copy_yddr_winapi();
    }
}

/// Build the WinAPI observer with the same CMake project tauri uses, then put
/// the DLL next to the rust-cli executable so `cargo build` / `cargo run`
/// produces a usable `winapi` diagnostic provider without a manual copy step.
/// The sidecar path in `diagnostics::install()` stays exe-relative.
fn build_and_copy_yddr_winapi() {
    let manifest_directory = PathBuf::from(
        env::var_os("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be defined"),
    );
    let source_directory = manifest_directory.join("../yddr/native/winapi");
    let out_directory = PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR must be defined"));
    let build_directory = out_directory.join("yddr-winapi-build");
    let configuration = if env::var("PROFILE").as_deref() == Ok("release") {
        "Release"
    } else {
        "Debug"
    };

    emit_rerun_if_changed(&source_directory);
    println!("cargo:rerun-if-env-changed=CMAKE_GENERATOR");
    println!("cargo:rerun-if-env-changed=CMAKE_GENERATOR_PLATFORM");

    run(
        Command::new("cmake")
            .arg("-S")
            .arg(&source_directory)
            .arg("-B")
            .arg(&build_directory)
            .arg("-DBUILD_TESTING=OFF"),
        "configure yddr-winapi",
    );
    run(
        Command::new("cmake")
            .arg("--build")
            .arg(&build_directory)
            .arg("--config")
            .arg(configuration)
            .arg("--target")
            .arg("yddr_winapi"),
        "build yddr-winapi",
    );

    let dll_path = locate_dll(&build_directory, configuration).unwrap_or_else(|| {
        panic!(
            "yddr-winapi build succeeded but {} was not found below {}",
            YDDR_DLL_NAME,
            build_directory.display()
        )
    });

    let Some(profile_directory) = profile_directory_from_out(&out_directory) else {
        println!(
            "cargo:warning=cannot resolve the profile directory from {:?}; keeping {} only in OUT_DIR",
            out_directory, YDDR_DLL_NAME
        );
        return;
    };
    let destination = profile_directory.join(YDDR_DLL_NAME);
    if let Err(error) = copy_if_changed(&dll_path, &destination) {
        println!(
            "cargo:warning=cannot copy {} to {:?}: {error}",
            YDDR_DLL_NAME, destination
        );
    }
}

/// Cargo uses both `target/<profile>/build/<pkg>-<hash>/out` and
/// `target/<profile>/build/<pkg>/<hash>/out`. The profile directory is always
/// the parent of the `build` directory, so do not count ancestors.
fn profile_directory_from_out(out_directory: &Path) -> Option<PathBuf> {
    out_directory
        .ancestors()
        .find(|path| path.file_name().is_some_and(|name| name == "build"))
        .and_then(Path::parent)
        .map(Path::to_path_buf)
}

fn emit_rerun_if_changed(directory: &Path) {
    let mut entries: Vec<_> = fs::read_dir(directory)
        .unwrap_or_else(|error| panic!("cannot enumerate {}: {error}", directory.display()))
        .map(|entry| {
            entry.unwrap_or_else(|error| {
                panic!(
                    "cannot inspect an entry below {}: {error}",
                    directory.display()
                )
            })
        })
        .collect();
    entries.sort_by_key(|entry| entry.file_name());
    for entry in entries {
        let path = entry.path();
        if path.is_dir() {
            let name = entry.file_name();
            if name == "build" || name == ".git" {
                continue;
            }
            emit_rerun_if_changed(&path);
        } else {
            println!("cargo:rerun-if-changed={}", path.display());
        }
    }
}

fn run(command: &mut Command, description: &str) {
    let status = command
        .status()
        .unwrap_or_else(|error| panic!("cannot {description}: {error}"));
    assert!(
        status.success(),
        "cannot {description}: exit status {status}"
    );
}

fn locate_dll(build_directory: &Path, configuration: &str) -> Option<PathBuf> {
    let configured = build_directory.join(configuration).join(YDDR_DLL_NAME);
    if configured.is_file() {
        return Some(configured);
    }
    let direct = build_directory.join(YDDR_DLL_NAME);
    direct.is_file().then_some(direct)
}

fn copy_if_changed(source: &Path, destination: &Path) -> std::io::Result<()> {
    let source_bytes = fs::read(source)?;
    if let Ok(destination_bytes) = fs::read(destination) {
        if destination_bytes == source_bytes {
            return Ok(());
        }
    }
    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::write(destination, source_bytes)
}
