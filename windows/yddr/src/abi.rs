use std::mem::size_of;

pub const ABI_MAJOR: u16 = 1;
pub const ABI_MINOR: u16 = 2;

#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AbiVersion {
    pub struct_bytes: u32,
    pub major: u16,
    pub minor: u16,
}

impl AbiVersion {
    pub const fn current() -> Self {
        Self {
            struct_bytes: size_of::<Self>() as u32,
            major: ABI_MAJOR,
            minor: ABI_MINOR,
        }
    }

    pub const fn is_compatible_with(self, other: Self) -> bool {
        self.struct_bytes == size_of::<Self>() as u32
            && other.struct_bytes == size_of::<Self>() as u32
            && self.major == other.major
            && self.minor >= other.minor
    }
}

#[cfg(test)]
mod tests {
    use super::ABI_MAJOR;
    use super::ABI_MINOR;
    use super::AbiVersion;

    #[test]
    fn abi_requires_matching_major_and_sufficient_minor() {
        let current = AbiVersion::current();
        assert_eq!(current.major, ABI_MAJOR);
        assert_eq!(current.minor, ABI_MINOR);
        assert!(current.is_compatible_with(current));

        let future_host = AbiVersion {
            minor: current.minor + 1,
            ..current
        };
        assert!(future_host.is_compatible_with(current));
        assert!(!current.is_compatible_with(future_host));

        let incompatible = AbiVersion {
            major: current.major + 1,
            ..current
        };
        assert!(!current.is_compatible_with(incompatible));
    }

    #[test]
    fn native_header_tracks_rust_abi_version() {
        let header = include_str!("../native/include/yddr_abi.h");
        assert!(header.contains(&format!("#define YDDR_ABI_MAJOR {ABI_MAJOR}")));
        assert!(header.contains(&format!("#define YDDR_ABI_MINOR {ABI_MINOR}")));
        assert!(header.contains("typedef struct YddrAbiVersion"));
    }
}
