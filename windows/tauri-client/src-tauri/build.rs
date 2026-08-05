use std::env;
use std::path::Path;
use std::path::PathBuf;
use std::process::Command;

const YDDR_DLL_NAME: &str = "yddr-winapi.dll";

fn main() {
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows") {
        build_yddr_winapi_resource();
    }
    tauri_build::build()
}

fn build_yddr_winapi_resource() {
    let manifest_directory = PathBuf::from(
        env::var_os("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be defined"),
    );
    let source_directory = manifest_directory.join("../../yddr/native/winapi");
    let build_directory = PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR must be defined"))
        .join("yddr-winapi-build");
    let configuration = if env::var("PROFILE").as_deref() == Ok("release") {
        "Release"
    } else {
        "Debug"
    };

    println!("cargo:rerun-if-changed={}", source_directory.display());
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
    println!(
        "cargo:rustc-env=YDDR_WINAPI_EMBEDDED_DLL={}",
        dll_path.display()
    );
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
