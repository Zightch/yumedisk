use std::env;
use std::fs;
use std::path::Path;
use std::path::PathBuf;
use std::process::Command;

const FIRST_PARTY_PLUGINS: &[&str] = &[
    "yumedisk-img.raw.dll",
    "yumedisk-img.vdi.dll",
    "yumedisk-img.vmdk.dll",
    "yumedisk-img.qcow2.dll",
];
const PLUGIN_TARGETS: &[&str] = &[
    "yumedisk-img-raw",
    "yumedisk-img-vdi",
    "yumedisk-img-vmdk",
    "yumedisk-img-qcow2",
    "yumedisk-img-mock",
    "yumedisk-img-noext",
    "yumedisk-img-segmented",
    "yumedisk-img-badabi",
    "yumedisk-img-badsize",
    "yumedisk-img-badentry",
    "yumedisk-img-badext",
    "yumedisk-img-mockcpp",
];

fn main() {
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows") {
        build_plugins();
    }
}

/// Build the mkfs first-party and test plugins with CMake, copy the first-party
/// DLLs next to the host executable, and expose the build output directories to
/// tests through `env!`.
fn build_plugins() {
    let manifest_directory = PathBuf::from(
        env::var_os("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR must be defined"),
    );
    let mkfs_directory = manifest_directory.join("../../mkfs");
    let out_directory = PathBuf::from(env::var_os("OUT_DIR").expect("OUT_DIR must be defined"));
    let build_directory = out_directory.join("img-host-mkfs-build");
    let configuration = if env::var("PROFILE").as_deref() == Ok("release") {
        "Release"
    } else {
        "Debug"
    };

    emit_rerun_if_changed(&mkfs_directory);
    println!("cargo:rerun-if-env-changed=CMAKE_GENERATOR");
    println!("cargo:rerun-if-env-changed=CMAKE_GENERATOR_PLATFORM");

    run(
        Command::new("cmake")
            .arg("-S")
            .arg(&mkfs_directory)
            .arg("-B")
            .arg(&build_directory)
            .arg("-DMKFS_BUILD_TESTS=ON")
            .arg(format!("-DCMAKE_BUILD_TYPE={configuration}")),
        "configure mkfs plugins",
    );
    run(
        Command::new("cmake")
            .arg("--build")
            .arg(&build_directory)
            .arg("--config")
            .arg(configuration)
            .arg("--target")
            .args(PLUGIN_TARGETS),
        "build mkfs plugins",
    );

    let configured_directory = build_directory.join(configuration);
    let plugin_directory = if configured_directory.join(FIRST_PARTY_PLUGINS[0]).is_file() {
        configured_directory
    } else {
        build_directory.clone()
    };
    println!(
        "cargo:rustc-env=IMG_HOST_PLUGIN_BUILD_DIR={}",
        plugin_directory.display()
    );
    let test_plugin_directory = build_directory.join("tests").join("plugins");
    if !test_plugin_directory.join("yumedisk-img.mock.dll").is_file() {
        panic!(
            "mkfs test plugins were not found below {}",
            test_plugin_directory.display()
        );
    }
    println!(
        "cargo:rustc-env=IMG_HOST_TEST_PLUGIN_DIR={}",
        test_plugin_directory.display()
    );

    let Some(profile_directory) = profile_directory_from_out(&out_directory) else {
        println!(
            "cargo:warning=cannot resolve the profile directory from {:?}; keeping plugins only in {}",
            out_directory,
            plugin_directory.display()
        );
        return;
    };
    for plugin_name in FIRST_PARTY_PLUGINS {
        if !plugin_directory.join(plugin_name).is_file() {
            panic!(
                "mkfs plugin build succeeded but {} was not found in {}",
                plugin_name,
                plugin_directory.display()
            );
        }
    }
    let plugin_entries = fs::read_dir(&plugin_directory).unwrap_or_else(|error| {
        panic!(
            "cannot enumerate {}: {error}",
            plugin_directory.display()
        )
    });
    for entry in plugin_entries {
        let entry = entry.unwrap_or_else(|error| {
            panic!(
                "cannot inspect an entry below {}: {error}",
                plugin_directory.display()
            )
        });
        let file_name = entry.file_name();
        let Some(file_name) = file_name.to_str() else {
            continue;
        };
        if !file_name.starts_with("yumedisk-img.") || !file_name.ends_with(".dll") {
            continue;
        }
        let source = entry.path();
        if !source.is_file() {
            continue;
        }
        let destination = profile_directory.join(file_name);
        if let Err(error) = copy_if_changed(&source, &destination) {
            println!(
                "cargo:warning=cannot copy {} to {:?}: {error}",
                file_name, destination
            );
        }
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
            let name = name.to_string_lossy();
            if name == ".git"
                || name == ".idea"
                || name == ".codebuddy"
                || name.starts_with("build")
                || name.starts_with("cmake-build")
            {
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

fn copy_if_changed(source: &Path, destination: &Path) -> std::io::Result<()> {
    let source_bytes = fs::read(source)?;
    if let Ok(destination_bytes) = fs::read(destination)
        && destination_bytes == source_bytes
    {
        return Ok(());
    }
    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::write(destination, source_bytes)
}
