use std::ffi::OsString;
use std::path::Path;
use std::path::PathBuf;

const YUMEDISK_DIRECTORY_NAME: &str = ".yumedisk";

pub(crate) fn resolve_yumedisk_root() -> Option<PathBuf> {
    resolve_home_directory().map(|home| yumedisk_root_from_home(&home))
}

fn resolve_home_directory() -> Option<PathBuf> {
    nonempty_environment("USERPROFILE")
        .map(PathBuf::from)
        .or_else(|| {
            let drive = nonempty_environment("HOMEDRIVE")?;
            let path = nonempty_environment("HOMEPATH")?;
            Some(PathBuf::from(drive).join(path))
        })
        .or_else(|| nonempty_environment("HOME").map(PathBuf::from))
}

fn nonempty_environment(name: &str) -> Option<OsString> {
    std::env::var_os(name).filter(|value| !value.is_empty())
}

fn yumedisk_root_from_home(home: &Path) -> PathBuf {
    home.join(YUMEDISK_DIRECTORY_NAME)
}

#[cfg(test)]
mod tests {
    use std::path::Path;

    use super::yumedisk_root_from_home;

    #[test]
    fn yumedisk_root_is_fixed_below_the_user_home() {
        assert_eq!(
            yumedisk_root_from_home(Path::new("C:\\Users\\0")),
            Path::new("C:\\Users\\0").join(".yumedisk")
        );
    }
}
