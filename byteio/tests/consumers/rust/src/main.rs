use std::ffi::c_void;
#[cfg(unix)]
use std::ffi::CString;
use std::sync::Arc;

use byteio::{ByteIo, ImportedByteIo, RawByteIo, Status};

const FLAG_READ_ONLY: u32 = 1 << 0;
const FLAG_FAIL_READ: u32 = 1 << 1;
const FLAG_FAIL_WRITE: u32 = 1 << 2;
const FLAG_FAIL_FILL: u32 = 1 << 3;
const FLAG_FAIL_FLUSH: u32 = 1 << 4;
const FLAG_SHORT_READ: u32 = 1 << 5;
const FLAG_SHORT_WRITE: u32 = 1 << 6;

type CreateFn = unsafe extern "C" fn(u64, u32) -> *mut RawByteIo;
type DestroyFn = unsafe extern "C" fn(*mut RawByteIo);

struct Provider {
    handle: *mut c_void,
    create: CreateFn,
    destroy: DestroyFn,
}

impl Provider {
    fn load(path: &str) -> Result<Self, String> {
        #[cfg(windows)]
        {
            use std::os::windows::ffi::OsStrExt;
            #[link(name = "kernel32")]
            unsafe extern "system" {
                fn LoadLibraryW(name: *const u16) -> *mut c_void;
                fn GetProcAddress(module: *mut c_void, name: *const u8) -> *mut c_void;
            }
            let wide: Vec<u16> = std::ffi::OsStr::new(path)
                .encode_wide()
                .chain(std::iter::once(0))
                .collect();
            let handle = unsafe { LoadLibraryW(wide.as_ptr()) };
            if handle.is_null() {
                return Err(format!("LoadLibraryW failed for {path}"));
            }
            let create = unsafe { GetProcAddress(handle, b"byteio_test_provider_create\0".as_ptr()) };
            let destroy =
                unsafe { GetProcAddress(handle, b"byteio_test_provider_destroy\0".as_ptr()) };
            if create.is_null() || destroy.is_null() {
                return Err(format!("missing provider entry in {path}"));
            }
            Ok(Self {
                handle,
                create: unsafe { std::mem::transmute::<*mut c_void, CreateFn>(create) },
                destroy: unsafe { std::mem::transmute::<*mut c_void, DestroyFn>(destroy) },
            })
        }
        #[cfg(unix)]
        {
            #[link(name = "dl")]
            unsafe extern "C" {
                fn dlopen(path: *const std::ffi::c_char, flags: i32) -> *mut c_void;
                fn dlsym(handle: *mut c_void, name: *const std::ffi::c_char) -> *mut c_void;
            }
            let c_path = CString::new(path).map_err(|_| "path contains NUL".to_string())?;
            let handle = unsafe { dlopen(c_path.as_ptr(), 2) };
            if handle.is_null() {
                return Err(format!("dlopen failed for {path}"));
            }
            let create = unsafe {
                dlsym(
                    handle,
                    b"byteio_test_provider_create\0".as_ptr().cast::<std::ffi::c_char>(),
                )
            };
            let destroy = unsafe {
                dlsym(
                    handle,
                    b"byteio_test_provider_destroy\0".as_ptr().cast::<std::ffi::c_char>(),
                )
            };
            if create.is_null() || destroy.is_null() {
                return Err(format!("missing provider entry in {path}"));
            }
            Ok(Self {
                handle,
                create: unsafe { std::mem::transmute::<*mut c_void, CreateFn>(create) },
                destroy: unsafe { std::mem::transmute::<*mut c_void, DestroyFn>(destroy) },
            })
        }
    }

    fn make(&self, size: u64, flags: u32) -> Result<(ImportedByteIo, *mut RawByteIo), String> {
        let raw = unsafe { (self.create)(size, flags) };
        if raw.is_null() {
            return Err("provider create failed".to_string());
        }
        let view = unsafe { ImportedByteIo::from_raw(raw) }.map_err(|e| e.to_string())?;
        Ok((view, raw))
    }
}

impl Drop for Provider {
    fn drop(&mut self) {
        #[cfg(windows)]
        {
            #[link(name = "kernel32")]
            unsafe extern "system" {
                fn FreeLibrary(module: *mut c_void) -> i32;
            }
            unsafe {
                FreeLibrary(self.handle);
            }
        }
        #[cfg(unix)]
        {
            #[link(name = "dl")]
            unsafe extern "C" {
                fn dlclose(handle: *mut c_void) -> i32;
            }
            unsafe {
                dlclose(self.handle);
            }
        }
    }
}

fn check(condition: bool, name: &str) {
    if !condition {
        eprintln!("FAIL {name}");
        std::process::exit(1);
    }
}

fn pass(name: &str) {
    println!("PASS {name}");
}

fn run(provider: &Provider) {
    check(
        std::mem::size_of::<RawByteIo>() == 56,
        "layout",
    );
    let (io, raw) = provider.make(64, 0).expect("create");
    check(io.as_ptr() == raw, "layout");
    check(unsafe { (*raw).abi_version == 1 && (*raw).struct_size == 56 }, "layout");
    check(io.size_bytes() == 64, "layout");
    pass("layout");

    let mut buffer = [0xFFu8; 128];
    check(io.read_at(0, &mut buffer[..64]) == Ok(()), "initial_read");
    check(buffer[..64].iter().all(|b| *b == 0), "initial_read");
    pass("initial_read");

    let mut data = [0u8; 10];
    for (index, byte) in data.iter_mut().enumerate() {
        *byte = 0x10 + index as u8;
    }
    check(io.write_at(3, &data) == Ok(()), "unaligned_cross_write");
    check(io.read_at(0, &mut buffer[..20]) == Ok(()), "unaligned_cross_write");
    for i in 0..20 {
        let expected = if (3..13).contains(&i) {
            0x10 + (i - 3) as u8
        } else {
            0
        };
        check(buffer[i] == expected, "unaligned_cross_write");
    }
    check(io.fill_range(13, 7, 0xA5) == Ok(()), "fill_sentinel");
    check(io.read_at(10, &mut buffer[..14]) == Ok(()), "fill_sentinel");
    check(
        buffer[0] == data[7] && buffer[1] == data[8] && buffer[2] == data[9],
        "fill_sentinel",
    );
    check(buffer[3] == 0xA5 && buffer[9] == 0xA5, "fill_sentinel");
    check(buffer[10] == 0 && buffer[13] == 0, "fill_sentinel");
    pass("unaligned_cross_write");
    pass("fill_sentinel");

    check(io.read_at(64, &mut []) == Ok(()), "zero_and_range");
    check(io.write_at(64, &[]) == Ok(()), "zero_and_range");
    check(io.fill_range(64, 0, 0x7F) == Ok(()), "zero_and_range");
    check(io.read_at(65, &mut []) == Err(Status::OutOfRange), "zero_and_range");
    check(io.write_at(64, &[1]) == Err(Status::OutOfRange), "zero_and_range");
    check(
        io.read_at(u64::MAX, &mut [1]) == Err(Status::OutOfRange),
        "zero_and_range",
    );
    check(
        io.fill_range(64, 1, 0) == Err(Status::OutOfRange),
        "zero_and_range",
    );
    // Null data with non-zero length is checked by the C/Go bindings and the
    // provider directly; the Rust slice API cannot construct a null slice.
    unsafe {
        check(
            byteio::validate_raw(std::ptr::null()) == Err(Status::InvalidArgument),
            "zero_and_range",
        );
    }
    pass("zero_and_range");
    unsafe { (provider.destroy)(raw) };

    {
        let (ro, raw) = provider.make(32, FLAG_READ_ONLY).expect("create ro");
        check(
            ro.write_at(0, &[1, 2, 3, 4]) == Err(Status::ReadOnly),
            "readonly",
        );
        check(ro.fill_range(0, 4, 9) == Err(Status::ReadOnly), "readonly");
        check(ro.write_at(32, &[]) == Ok(()), "readonly");
        check(ro.fill_range(32, 0, 9) == Ok(()), "readonly");
        check(ro.write_at(33, &[]) == Err(Status::OutOfRange), "readonly");
        let mut got = [1u8; 4];
        check(ro.read_at(0, &mut got) == Ok(()), "readonly");
        check(got == [0, 0, 0, 0], "readonly");
        unsafe { (provider.destroy)(raw) };
        pass("readonly");
    }

    {
        let mut scratch = [0u8; 8];
        let (bad, raw) = provider.make(32, FLAG_FAIL_READ).unwrap();
        check(bad.read_at(0, &mut scratch) == Err(Status::IoError), "faults");
        unsafe { (provider.destroy)(raw) };
        let (bad, raw) = provider.make(32, FLAG_FAIL_WRITE).unwrap();
        check(bad.write_at(0, &scratch) == Err(Status::IoError), "faults");
        unsafe { (provider.destroy)(raw) };
        let (bad, raw) = provider.make(32, FLAG_FAIL_FILL).unwrap();
        check(bad.fill_range(0, 8, 1) == Err(Status::IoError), "faults");
        unsafe { (provider.destroy)(raw) };
        let (bad, raw) = provider.make(32, FLAG_FAIL_FLUSH).unwrap();
        check(bad.flush() == Err(Status::IoError), "faults");
        unsafe { (provider.destroy)(raw) };
        let (bad, raw) = provider.make(32, FLAG_SHORT_READ).unwrap();
        check(bad.read_at(0, &mut scratch) == Err(Status::IoError), "faults");
        unsafe { (provider.destroy)(raw) };
        let (bad, raw) = provider.make(32, FLAG_SHORT_WRITE).unwrap();
        check(bad.write_at(0, &scratch) == Err(Status::IoError), "faults");
        unsafe { (provider.destroy)(raw) };
        pass("faults");
    }

    {
        let (io, raw) = provider.make(32, 0).unwrap();
        check(io.write_at(0, &[1, 1, 1, 1]) == Ok(()), "flush_order");
        check(io.fill_range(4, 4, 0x22) == Ok(()), "flush_order");
        check(io.write_at(8, &[3, 3]) == Ok(()), "flush_order");
        check(io.write_at(0, &[2, 2, 2, 2]) == Ok(()), "flush_order");
        check(io.flush() == Ok(()), "flush_order");
        let mut got = [0u8; 10];
        check(io.read_at(0, &mut got) == Ok(()), "flush_order");
        check(
            got[0] == 2
                && got[3] == 2
                && got[4] == 0x22
                && got[7] == 0x22
                && got[8] == 3
                && got[9] == 3,
            "flush_order",
        );
        unsafe { (provider.destroy)(raw) };
        pass("flush_order");
    }

    {
        let (io, raw) = provider.make(2048, 0).unwrap();
        let io = Arc::new(io);
        std::thread::scope(|scope| {
            for worker in 0..4u64 {
                let io = Arc::clone(&io);
                scope.spawn(move || {
                    let region = worker * 256;
                    let value = (worker + 1) as u8;
                    let pattern = [0xCCu8; 8];
                    for i in 0..60u64 {
                        let slot = region + (i % 8) * 8;
                        io.fill_range(region, 256, value).unwrap();
                        io.write_at(slot, &pattern).unwrap();
                        let mut got = [0u8; 8];
                        io.read_at(slot, &mut got).unwrap();
                        assert_eq!(got, pattern);
                    }
                    io.fill_range(region, 256, value).unwrap();
                    io.write_at(region, &pattern).unwrap();
                });
            }
        });
        for worker in 0..4u64 {
            let mut region = [0u8; 256];
            io.read_at(worker * 256, &mut region).unwrap();
            check(region[..8].iter().all(|b| *b == 0xCC), "concurrency");
            check(
                region[8..].iter().all(|b| *b == (worker + 1) as u8),
                "concurrency",
            );
        }
        check(io.flush() == Ok(()), "concurrency");
        unsafe { (provider.destroy)(raw) };
        pass("concurrency");
    }

    {
        let (original, raw) = provider.make(32, 0).unwrap();
        let copy = unsafe { std::ptr::read(raw) };
        let copy_view = unsafe { ImportedByteIo::from_raw(std::ptr::addr_of!(copy) as *mut RawByteIo) }
            .expect("copy descriptor");
        check(copy_view.size_bytes() == 32, "lifecycle");
        check(original.write_at(0, b"original") == Ok(()), "lifecycle");
        let mut out = [0u8; 8];
        check(copy_view.read_at(0, &mut out) == Ok(()), "lifecycle");
        check(&out == b"original", "lifecycle");
        check(copy_view.write_at(8, b"copycopy") == Ok(()), "lifecycle");
        check(original.read_at(8, &mut out) == Ok(()), "lifecycle");
        check(&out == b"copycopy", "lifecycle");
        unsafe { (provider.destroy)(raw) };
        std::mem::forget(copy_view);
        std::mem::forget(copy);
        pass("lifecycle");
    }

    {
        let (real, raw) = provider.make(16, 0).unwrap();
        let mut fake = unsafe { std::ptr::read(raw) };
        fake.abi_version = 99;
        check(
            unsafe { ImportedByteIo::from_raw(std::ptr::addr_of_mut!(fake)) }.is_err(),
            "abi_validation",
        );
        let mut fake2 = unsafe { std::ptr::read(raw) };
        fake2.struct_size = 32;
        check(
            unsafe { ImportedByteIo::from_raw(std::ptr::addr_of_mut!(fake2)) }.is_err(),
            "abi_validation",
        );
        let mut fake3 = unsafe { std::ptr::read(raw) };
        fake3.flush = None;
        check(
            unsafe { ImportedByteIo::from_raw(std::ptr::addr_of_mut!(fake3)) }.is_err(),
            "abi_validation",
        );
        check(real.flush() == Ok(()), "abi_validation");
        // Avoid running RawByteIo destructors (none) on the copies.
        std::mem::forget(fake);
        std::mem::forget(fake2);
        std::mem::forget(fake3);
        unsafe { (provider.destroy)(raw) };
        pass("abi_validation");
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 2 {
        eprintln!("usage: {} <provider-library>", args[0]);
        std::process::exit(2);
    }
    let provider = Provider::load(&args[1]).unwrap_or_else(|error| {
        eprintln!("load failed: {error}");
        std::process::exit(2);
    });
    run(&provider);
    drop(provider);
    println!("MATRIX_OK rust-consumer {}", args[1]);
}
