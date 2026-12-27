use std::fs;
use std::path::Path;
use std::path::PathBuf;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::time::SystemTime;
use std::time::UNIX_EPOCH;

use backend_rust::BackendError;
use img_host::FormatSource;
use img_host::ImgHost;
use img_host::ImgHostError;
use img_host::PluginLoadErrorKind;

const TEST_PLUGIN_DIR: &str = env!("IMG_HOST_TEST_PLUGIN_DIR");
const PLUGIN_BUILD_DIR: &str = env!("IMG_HOST_PLUGIN_BUILD_DIR");

struct TempDir {
    path: PathBuf,
}

impl TempDir {
    fn new(tag: &str) -> Self {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .expect("system clock")
            .as_nanos();
        let path = std::env::temp_dir().join(format!(
            "img-host-test-{tag}-{}-{nanos}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        fs::create_dir_all(&path).expect("create temp dir");
        Self { path }
    }

    fn path(&self) -> &Path {
        &self.path
    }

    fn join(&self, name: &str) -> PathBuf {
        self.path.join(name)
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.path);
    }
}

#[test]
fn loads_valid_plugins_and_records_bad_ones() {
    let host = ImgHost::load_from_dir(TEST_PLUGIN_DIR);

    let formats = host.formats();
    let names: Vec<_> = formats.iter().map(|format| format.name.as_str()).collect();
    assert_eq!(names, vec!["raw", "mock", "noext", "segmented"]);

    let raw = &formats[0];
    assert_eq!(raw.source, FormatSource::Builtin);
    assert_eq!(raw.extensions, vec![".img".to_string(), ".raw".to_string()]);
    assert_eq!(raw.plugin_file, None);

    let mock = &formats[1];
    assert_eq!(mock.source, FormatSource::Plugin);
    assert_eq!(mock.extensions, vec![".mock".to_string()]);
    assert_eq!(mock.plugin_file.as_deref(), Some("yumedisk-img.mock.dll"));

    let noext = &formats[2];
    assert_eq!(noext.source, FormatSource::Plugin);
    assert!(noext.extensions.is_empty());

    let errors = host.load_errors();
    assert_eq!(errors.len(), 5, "errors: {errors:#?}");

    let error_for = |file: &str| {
        errors
            .iter()
            .find(|error| error.plugin_file == file)
            .unwrap_or_else(|| panic!("missing load error for {file}: {errors:#?}"))
    };
    assert_eq!(
        error_for("yumedisk-img.badabi.dll").kind,
        PluginLoadErrorKind::AbiVersionMismatch {
            actual: 0,
            expected: 1,
        }
    );
    assert_eq!(
        error_for("yumedisk-img.badentry.dll").kind,
        PluginLoadErrorKind::EntryMissing
    );
    assert!(matches!(
        error_for("yumedisk-img.badext.dll").kind,
        PluginLoadErrorKind::ExtensionInvalid(_)
    ));
    assert_eq!(
        error_for("yumedisk-img.badsize.dll").kind,
        PluginLoadErrorKind::StructSizeMismatch {
            actual: 28,
            expected: 32,
        }
    );
    assert_eq!(
        error_for("yumedisk-img.mockcpp.dll").kind,
        PluginLoadErrorKind::ExtensionConflict {
            extension: ".mock".to_string(),
            existing: "yumedisk-img.mock.dll".to_string(),
        }
    );
    for error in errors {
        assert!(!error.to_string().is_empty());
    }
}

#[test]
fn raw_plugin_file_is_skipped_and_first_party_plugins_are_loaded() {
    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);
    assert!(
        host.load_errors().is_empty(),
        "unexpected load errors: {:#?}",
        host.load_errors()
    );
    let formats = host.formats();
    let names: Vec<_> = formats.iter().map(|format| format.name.as_str()).collect();
    assert_eq!(names, vec!["raw", "qcow2", "vdi", "vmdk"]);
    assert_eq!(formats[0].source, FormatSource::Builtin);
    assert_eq!(formats[0].plugin_file, None);
    assert_eq!(formats[1].source, FormatSource::Plugin);
    assert_eq!(formats[1].extensions, vec![".qcow2".to_string()]);
    assert_eq!(
        formats[1].plugin_file.as_deref(),
        Some("yumedisk-img.qcow2.dll")
    );
    assert_eq!(formats[2].source, FormatSource::Plugin);
    assert_eq!(formats[2].extensions, vec![".vdi".to_string()]);
    assert_eq!(
        formats[2].plugin_file.as_deref(),
        Some("yumedisk-img.vdi.dll")
    );
    assert_eq!(formats[3].source, FormatSource::Plugin);
    assert_eq!(formats[3].extensions, vec![".vmdk".to_string()]);
    assert_eq!(
        formats[3].plugin_file.as_deref(),
        Some("yumedisk-img.vmdk.dll")
    );
}

#[test]
fn qcow2_create_open_read_write_and_read_only() {
    let temp = TempDir::new("qcow2");
    let image = temp.join("disk.qcow2");
    let size_bytes = 4 * 1024 * 1024;

    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);
    let created = host
        .create_new_plugin("qcow2", &image, size_bytes, 512)
        .expect("create qcow2 image");
    assert_eq!(created.format, "qcow2");
    assert_eq!(created.size_bytes, size_bytes);
    assert!(!created.read_only);

    let pattern = vec![0x5Au8; 4096];
    created
        .media
        .write_locked(1024, &pattern)
        .expect("write qcow2 blocks");
    drop(created);

    let mut readback = vec![0u8; 4096];
    let reopened = host
        .open_existing(&image, false, 512)
        .expect("reopen qcow2 image");
    assert_eq!(reopened.format, "qcow2");
    assert_eq!(reopened.size_bytes, size_bytes);
    reopened
        .media
        .read_locked(1024, &mut readback)
        .expect("read qcow2 blocks");
    assert_eq!(readback, pattern);

    let read_only = host
        .open_existing(&image, true, 512)
        .expect("open qcow2 read-only");
    assert!(read_only.read_only);
    assert_eq!(
        read_only
            .media
            .write_locked(0, &[1, 2, 3])
            .expect_err("read-only rejects writes"),
        BackendError::InvalidParameter
    );
}

#[test]
fn vmdk_create_open_read_write_and_read_only() {
    let temp = TempDir::new("vmdk");
    let image = temp.join("disk.vmdk");
    let size_bytes = 4 * 1024 * 1024;

    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);
    let created = host
        .create_new_plugin("vmdk", &image, size_bytes, 512)
        .expect("create vmdk image");
    assert_eq!(created.format, "vmdk");
    assert_eq!(created.size_bytes, size_bytes);
    assert!(!created.read_only);

    let pattern = vec![0x3Cu8; 4096];
    created
        .media
        .write_locked(1024, &pattern)
        .expect("write vmdk blocks");
    drop(created);

    let mut readback = vec![0u8; 4096];
    let reopened = host
        .open_existing(&image, false, 512)
        .expect("reopen vmdk image");
    assert_eq!(reopened.format, "vmdk");
    assert_eq!(reopened.size_bytes, size_bytes);
    reopened
        .media
        .read_locked(1024, &mut readback)
        .expect("read vmdk blocks");
    assert_eq!(readback, pattern);

    let read_only = host
        .open_existing(&image, true, 512)
        .expect("open vmdk read-only");
    assert!(read_only.read_only);
    assert_eq!(
        read_only
            .media
            .write_locked(0, &[1, 2, 3])
            .expect_err("read-only rejects writes"),
        BackendError::InvalidParameter
    );
}

#[test]
fn vdi_create_open_read_write_and_module_lifetime() {
    let temp = TempDir::new("vdi");
    let image = temp.join("disk.vdi");
    let size_bytes = 4 * 1024 * 1024;

    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);
    let created = host
        .create_new_plugin("VDI", &image, size_bytes, 512)
        .expect("create vdi image");
    assert_eq!(created.format, "vdi");
    assert_eq!(created.size_bytes, size_bytes);
    assert!(!created.read_only);
    assert!(created.media.source_ptr(0, 512).is_none());
    assert!(created.media.target_ptr(0, 512).is_none());
    assert!(created.media.media_section_handle().is_none());

    let pattern = vec![0xA5u8; 4096];
    created
        .media
        .write_locked(0, &pattern)
        .expect("write first blocks");
    assert_eq!(
        created
            .media
            .adopt_pending(vec![(4096, vec![0x5A; 4096])])
            .expect("adopt pending"),
        1
    );

    /* The media keeps the module alive after the registry is dropped. */
    drop(host);
    let mut readback = vec![0u8; 4096];
    created
        .media
        .read_locked(0, &mut readback)
        .expect("read after registry drop");
    assert_eq!(readback, pattern);
    drop(created);

    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);
    let opened = host
        .open_existing(&image, false, 512)
        .expect("reopen vdi image");
    assert_eq!(opened.format, "vdi");
    assert_eq!(opened.size_bytes, size_bytes);
    assert!(!opened.read_only);
    let mut adopted = vec![0u8; 4096];
    opened
        .media
        .read_locked(4096, &mut adopted)
        .expect("read adopted blocks");
    assert!(adopted.iter().all(|byte| *byte == 0x5A));

    let read_only = host
        .open_existing(&image, true, 512)
        .expect("open vdi read-only");
    assert!(read_only.read_only);
    assert_eq!(
        read_only
            .media
            .write_locked(0, &[1, 2, 3])
            .expect_err("read-only rejects writes"),
        BackendError::InvalidParameter
    );
    let mut read_only_buffer = vec![0u8; 4096];
    read_only
        .media
        .read_locked(0, &mut read_only_buffer)
        .expect("read-only read");
    assert_eq!(read_only_buffer, pattern);
}

#[test]
fn read_only_file_falls_back_to_read_only_open() {
    let temp = TempDir::new("vdi-ro-fallback");
    let image = temp.join("disk.vdi");
    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);
    let created = host
        .create_new_plugin("vdi", &image, 4 * 1024 * 1024, 512)
        .expect("create vdi image");
    created
        .media
        .write_locked(0, b"read-only-fallback")
        .expect("write vdi image");
    drop(created);

    let original = fs::metadata(&image).expect("vdi metadata").permissions();
    let mut permissions = original.clone();
    permissions.set_readonly(true);
    fs::set_permissions(&image, permissions).expect("set vdi readonly");

    let opened = host
        .open_existing(&image, false, 512)
        .expect("read-only file falls back to read-only open");
    assert!(opened.read_only);
    let mut buffer = [0u8; 18];
    opened
        .media
        .read_locked(0, &mut buffer)
        .expect("read fallback vdi");
    assert_eq!(&buffer, b"read-only-fallback");

    drop(opened);
    fs::set_permissions(&image, original).expect("clear vdi readonly");
}

#[test]
fn vdi_hidden_filename_and_invalid_image_errors() {
    let temp = TempDir::new("vdi-hidden");
    let hidden = temp.path().join(".vdi");
    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);

    let created = host
        .create_new_plugin("vdi", &hidden, 4 * 1024 * 1024, 512)
        .expect("create hidden-name vdi");
    assert_eq!(created.format, "vdi");
    drop(created);

    let reopened = host
        .open_existing(&hidden, false, 512)
        .expect("hidden name matches .vdi extension");
    assert_eq!(reopened.format, "vdi");

    let invalid = temp.join("broken.vdi");
    fs::write(&invalid, b"not a vdi image").expect("write invalid image");
    let error = host
        .open_existing(&invalid, false, 512)
        .err()
        .expect("invalid vdi must fail");
    match error {
        ImgHostError::InvalidImage {
            format,
            status,
            status_text,
            ..
        } => {
            assert_eq!(format, "vdi");
            assert_eq!(status, 7);
            assert_eq!(status_text, "layout-error");
        }
        other => panic!("unexpected error: {other:?}"),
    }
}

#[test]
fn raw_matching_uses_extension_and_no_suffix_rules() {
    let temp = TempDir::new("raw");
    let host = ImgHost::load_from_dir(temp.path());
    assert!(host.load_errors().is_empty());
    assert_eq!(host.formats().len(), 1);

    let cases = [("disk.img", vec![1u8; 1024]), ("disk.raw", vec![2u8; 1024])];
    for (name, data) in &cases {
        let path = temp.join(name);
        fs::write(&path, data).expect("write raw file");
        let opened = host
            .open_existing(&path, false, 512)
            .unwrap_or_else(|error| panic!("open {name}: {error}"));
        assert_eq!(opened.format, "raw");
        assert_eq!(opened.size_bytes, 1024);
        assert!(!opened.read_only);
        let mut buffer = vec![0u8; 1024];
        opened.media.read_locked(0, &mut buffer).expect("read raw");
        assert_eq!(&buffer, data);
    }

    let no_suffix = temp.join("plain");
    fs::write(&no_suffix, vec![3u8; 1024]).expect("write suffixless raw file");
    let opened = host
        .open_existing(&no_suffix, false, 512)
        .expect("no suffix matches raw");
    assert_eq!(opened.format, "raw");
    let mut buffer = vec![0u8; 1024];
    opened
        .media
        .read_locked(0, &mut buffer)
        .expect("read suffixless raw");
    assert!(buffer.iter().all(|byte| *byte == 3));

    let trailing_dot = temp.join("trailing");
    fs::write(&trailing_dot, vec![4u8; 1024]).expect("write trailing-dot raw file");
    let opened = host
        .open_existing(
            &PathBuf::from(format!("{}.", trailing_dot.display())),
            false,
            512,
        )
        .expect("trailing dot matches raw");
    assert_eq!(opened.format, "raw");

    let unknown = temp.join("disk.xyz");
    fs::write(&unknown, vec![0u8; 1024]).expect("write unknown file");
    match host
        .open_existing(&unknown, false, 512)
        .err()
        .expect("unknown extension must fail")
    {
        ImgHostError::NoMatchingFormat {
            extension,
            load_errors,
            ..
        } => {
            assert_eq!(extension, ".xyz");
            assert!(load_errors.is_empty());
        }
        other => panic!("unexpected error: {other:?}"),
    }

    let missing = temp.join("missing.img");
    assert!(matches!(
        host.open_existing(&missing, false, 512).err(),
        Some(ImgHostError::FileNotFound { .. })
    ));

    fs::write(&missing, Vec::<u8>::new()).expect("write empty file");
    let error = host
        .open_existing(&missing, false, 512)
        .err()
        .expect("empty raw file must fail");
    assert!(matches!(error, ImgHostError::RawOpenFailed { .. }));
}

#[test]
fn mock_plugin_opens_created_media_and_no_match_lists_load_errors() {
    let temp = TempDir::new("mock");
    let host = ImgHost::load_from_dir(TEST_PLUGIN_DIR);
    let image = temp.join("disk.mock");

    let created = host
        .create_new_plugin("mock", &image, 8192, 512)
        .expect("create mock image");
    assert_eq!(created.format, "mock");
    assert_eq!(created.size_bytes, 8192);
    created
        .media
        .write_locked(0, b"mock-data")
        .expect("write mock image");
    drop(created);

    let opened = host
        .open_existing(&image, false, 512)
        .expect("open mock image");
    assert_eq!(opened.format, "mock");
    let mut buffer = [0u8; 9];
    opened.media.read_locked(0, &mut buffer).expect("read mock");
    assert_eq!(&buffer, b"mock-data");

    let unmatched = temp.join("disk.vdi");
    fs::write(&unmatched, b"anything").expect("write unmatched file");
    let error = host
        .open_existing(&unmatched, false, 512)
        .err()
        .expect("unmatched extension must fail");
    match &error {
        ImgHostError::NoMatchingFormat {
            extension,
            load_errors,
            ..
        } => {
            assert_eq!(extension, ".vdi");
            assert_eq!(load_errors.len(), 5);
            let text = error.to_string();
            assert!(text.contains("yumedisk-img.badabi.dll"), "{text}");
            assert!(text.contains("yumedisk-img.mockcpp.dll"), "{text}");
        }
        other => panic!("unexpected error: {other:?}"),
    }
}

#[test]
fn create_errors_and_existing_file_protection() {
    let temp = TempDir::new("create-errors");
    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);

    assert!(matches!(
        host.create_new_plugin("raw", &temp.join("x.img"), 4096, 512),
        Err(ImgHostError::RawFormatNotSupported { .. })
    ));
    assert!(matches!(
        host.create_new_plugin("missing", &temp.join("x.missing"), 4096, 512),
        Err(ImgHostError::FormatNotFound { .. })
    ));
    assert!(matches!(
        host.create_new_plugin("../evil", &temp.join("x.vdi"), 4096, 512),
        Err(ImgHostError::InvalidFormatName { .. })
    ));
    assert!(matches!(
        host.create_new_plugin("vdi", &temp.join("zero.vdi"), 0, 512),
        Err(ImgHostError::InvalidCapacity { size_bytes: 0 })
    ));
    assert!(matches!(
        host.create_new_plugin("vdi", &temp.join("odd.vdi"), 513, 512),
        Err(ImgHostError::InvalidCapacity { size_bytes: 513 })
    ));

    let existing = temp.join("existing.vdi");
    fs::write(&existing, b"keep me").expect("write existing file");
    let error = match host.create_new_plugin("vdi", &existing, 4 * 1024 * 1024, 512) {
        Ok(_) => panic!("MUST_CREATE on an existing file must fail"),
        Err(error) => error,
    };
    match error {
        ImgHostError::PluginOpenFailed {
            format,
            status,
            status_text,
            ..
        } => {
            assert_eq!(format, "vdi");
            assert_eq!(status, 4);
            assert_eq!(status_text, "already-exists");
        }
        other => panic!("unexpected error: {other:?}"),
    }
    assert_eq!(
        fs::read(&existing).expect("read existing file"),
        b"keep me",
        "failed MUST_CREATE must not remove an existing file"
    );
}

#[test]
fn format_for_path_matches_builtin_raw_rules_without_existing_file() {
    let temp = TempDir::new("format-raw");
    let host = ImgHost::load_from_dir(temp.path());

    for name in ["disk.img", "disk.raw", "plain", "trailing.", "UPPER.IMG"] {
        let path = temp.join(name);
        assert_eq!(
            host.format_for_path(&path).expect("raw match"),
            "raw",
            "path {name}"
        );
    }
    let missing = temp.join("missing.img");
    assert_eq!(
        host.format_for_path(&missing).expect("missing raw path"),
        "raw"
    );

    let unknown = temp.join("disk.xyz");
    match host
        .format_for_path(&unknown)
        .expect_err("unknown extension must fail")
    {
        ImgHostError::NoMatchingFormat {
            extension,
            load_errors,
            ..
        } => {
            assert_eq!(extension, ".xyz");
            assert!(load_errors.is_empty());
        }
        other => panic!("unexpected error: {other:?}"),
    }
}

#[test]
fn format_for_path_resolves_loaded_plugins_case_insensitively() {
    let temp = TempDir::new("format-plugin");
    let host = ImgHost::load_from_dir(PLUGIN_BUILD_DIR);

    for name in ["disk.vdi", "DISK.VDI", "dir/DISK.Vdi", ".vdi"] {
        let path = temp.join(name);
        assert_eq!(
            host.format_for_path(&path).expect("vdi match"),
            "vdi",
            "path {name}"
        );
    }
    for name in ["disk.vmdk", "DISK.VMDK", "dir/DISK.Vmdk", ".vmdk"] {
        let path = temp.join(name);
        assert_eq!(
            host.format_for_path(&path).expect("vmdk match"),
            "vmdk",
            "path {name}"
        );
    }
    for name in ["disk.qcow2", "DISK.QCOW2", "dir/DISK.Qcow2", ".qcow2"] {
        let path = temp.join(name);
        assert_eq!(
            host.format_for_path(&path).expect("qcow2 match"),
            "qcow2",
            "path {name}"
        );
    }
    assert_eq!(
        host.format_for_path(&temp.join("disk.img"))
            .expect("img stays raw"),
        "raw"
    );
    assert_eq!(
        host.format_for_path(&temp.join("plain"))
            .expect("suffixless stays raw"),
        "raw"
    );

    let error = host
        .format_for_path(&temp.join("disk.unknown"))
        .expect_err("unknown extension must fail");
    assert!(matches!(error, ImgHostError::NoMatchingFormat { .. }));
}

#[test]
fn missing_directory_records_load_error_and_keeps_raw() {
    let temp = TempDir::new("missing-dir");
    let missing = temp.join("does-not-exist");
    let host = ImgHost::load_from_dir(&missing);
    assert_eq!(host.formats().len(), 1);
    assert_eq!(host.formats()[0].name, "raw");
    assert_eq!(host.load_errors().len(), 1);
    assert!(matches!(
        host.load_errors()[0].kind,
        PluginLoadErrorKind::DirectoryUnreadable(_)
    ));
}

#[test]
fn all_plugin_format_names_are_loaded_without_special_exclusions() {
    let temp = TempDir::new("all-plugin-names");
    fs::copy(
        Path::new(TEST_PLUGIN_DIR).join("yumedisk-img.mock.dll"),
        temp.join("yumedisk-img.vhd.dll"),
    )
    .expect("copy vhd plugin");
    fs::copy(
        Path::new(TEST_PLUGIN_DIR).join("yumedisk-img.segmented.dll"),
        temp.join("yumedisk-img.vhdx.dll"),
    )
    .expect("copy vhdx plugin");

    let host = ImgHost::load_from_dir(temp.path());
    let formats = host.formats();
    let names: Vec<_> = formats.iter().map(|format| format.name.as_str()).collect();
    assert_eq!(names, vec!["raw", "vhd", "vhdx"]);
    assert_eq!(formats[1].extensions, vec![".mock".to_string()]);
    assert_eq!(formats[2].extensions, vec![".seg".to_string()]);
    assert!(host.load_errors().is_empty());
}

#[test]
fn reserved_auto_and_raw_plugin_files_are_skipped_in_any_case() {
    for variant in [
        "auto", "AUTO", "AuTo", "aUtO", "raw", "RAW", "RaW", "rAw",
    ] {
        let temp = TempDir::new("reserved-plugin");
        let file_name = format!("yumedisk-img.{variant}.dll");
        fs::copy(
            Path::new(TEST_PLUGIN_DIR).join("yumedisk-img.mock.dll"),
            temp.join(&file_name),
        )
        .expect("copy reserved plugin file");

        let host = ImgHost::load_from_dir(temp.path());
        let formats = host.formats();
        let names: Vec<_> = formats.iter().map(|format| format.name.as_str()).collect();
        assert_eq!(names, vec!["raw"], "reserved plugin {file_name} was loaded");
        assert!(
            host.load_errors().is_empty(),
            "reserved plugin {file_name} should be skipped silently: {:#?}",
            host.load_errors()
        );
        let error = host
            .format_for_path(&temp.join("disk.mock"))
            .expect_err("reserved plugin must not register .mock");
        assert!(matches!(error, ImgHostError::NoMatchingFormat { .. }));
    }
}
