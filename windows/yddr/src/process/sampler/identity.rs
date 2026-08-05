use std::fs::File;
use std::io::Read;
use std::path::Path;

use object::Object;
use object::read::ReadCache;
use sha2::Digest;
use sha2::Sha256;

use crate::module_flag;
use crate::schema::ModuleDictionaryValue;

const BUILD_HEADER_BYTES: u64 = 64 * 1024;

pub(super) struct ModuleIdentity {
    pub value: ModuleDictionaryValue,
    pub image_name: Option<String>,
    pub pdb_name: Option<String>,
    pub degraded: bool,
    pub error: Option<String>,
}

pub(super) fn inspect_module(path: &Path, base_address: u64, image_size: u64) -> ModuleIdentity {
    let image_name = path
        .file_name()
        .map(|name| name.to_string_lossy().into_owned())
        .filter(|name| !name.is_empty());
    let normalized = normalize_path(path);
    let path_hash = sha256(normalized.as_bytes());
    let mut value = ModuleDictionaryValue {
        flags: module_flag::PATH_HASH,
        base_address,
        image_size,
        image_name_id: 0,
        pdb_name_id: 0,
        path_hash,
        build_id: [0; 32],
        pdb_guid: [0; 16],
        pdb_age: 0,
    };
    if image_name.is_some() {
        value.flags |= module_flag::IMAGE_NAME;
    }
    let error_image_name = image_name
        .clone()
        .unwrap_or_else(|| "<unnamed-module>".to_string());

    match read_build_identity(path) {
        Ok(build) => {
            value.flags |= module_flag::BUILD_ID;
            value.build_id = build.build_id;
            value.pdb_guid = build.pdb_guid;
            value.pdb_age = build.pdb_age;
            if build.pdb_guid != [0; 16] {
                value.flags |= module_flag::PDB_ID;
            }
            if build.pdb_name.is_some() {
                value.flags |= module_flag::PDB_NAME;
            }
            ModuleIdentity {
                value,
                image_name,
                pdb_name: build.pdb_name,
                degraded: false,
                error: None,
            }
        }
        Err(error) => ModuleIdentity {
            value,
            image_name,
            pdb_name: None,
            degraded: true,
            error: Some(format!(
                "cannot read module identity for {}: {error}",
                error_image_name
            )),
        },
    }
}

pub(super) fn normalize_path(path: &Path) -> String {
    path.to_string_lossy().replace('/', "\\").to_lowercase()
}

struct BuildIdentity {
    build_id: [u8; 32],
    pdb_guid: [u8; 16],
    pdb_age: u32,
    pdb_name: Option<String>,
}

fn read_build_identity(path: &Path) -> Result<BuildIdentity, String> {
    let mut file = File::open(path).map_err(|error| error.to_string())?;
    let file_bytes = file.metadata().map_err(|error| error.to_string())?.len();
    let mut header = Vec::new();
    file.by_ref()
        .take(BUILD_HEADER_BYTES)
        .read_to_end(&mut header)
        .map_err(|error| error.to_string())?;
    let cache = ReadCache::new(file);
    let object = object::File::parse(&cache).map_err(|error| error.to_string())?;
    let pdb = object.pdb_info().map_err(|error| error.to_string())?;
    let mut pdb_guid = [0u8; 16];
    let mut pdb_age = 0u32;
    let mut pdb_name = None;
    if let Some(info) = pdb {
        pdb_guid = info.guid();
        pdb_age = info.age();
        pdb_name = pdb_basename(info.path());
    }

    let mut hasher = Sha256::new();
    hasher.update(b"yddr-pe-build-id-v1");
    hasher.update(file_bytes.to_le_bytes());
    hasher.update(&header);
    hasher.update(pdb_guid);
    hasher.update(pdb_age.to_le_bytes());
    let mut build_id = [0u8; 32];
    build_id.copy_from_slice(&hasher.finalize());
    Ok(BuildIdentity {
        build_id,
        pdb_guid,
        pdb_age,
        pdb_name,
    })
}

fn pdb_basename(path: &[u8]) -> Option<String> {
    let name = path
        .rsplit(|byte| *byte == b'\\' || *byte == b'/')
        .next()
        .unwrap_or(path);
    (!name.is_empty()).then(|| String::from_utf8_lossy(name).into_owned())
}

fn sha256(bytes: &[u8]) -> [u8; 32] {
    let mut result = [0u8; 32];
    result.copy_from_slice(&Sha256::digest(bytes));
    result
}

#[cfg(test)]
mod tests {
    use super::inspect_module;
    use crate::module_flag;

    #[test]
    fn current_executable_has_private_path_hash_and_stable_build_identity() {
        let executable = std::env::current_exe().expect("current executable");
        let first = inspect_module(&executable, 0x1000, 0x2000);
        let second = inspect_module(&executable, 0x1000, 0x2000);
        assert!(!first.degraded, "{:?}", first.error);
        assert_eq!(first.value.path_hash, second.value.path_hash);
        assert_eq!(first.value.build_id, second.value.build_id);
        assert_ne!(first.value.path_hash, [0; 32]);
        assert_ne!(first.value.build_id, [0; 32]);
        assert_ne!(first.value.flags & module_flag::PATH_HASH, 0);
        assert_ne!(first.value.flags & module_flag::BUILD_ID, 0);
        assert!(first.image_name.is_some());
    }
}
