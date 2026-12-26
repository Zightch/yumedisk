fn main() {
    for path in [
        "../AppKernel/include/appkernel.h",
        "../AppKernel/src/appkernel.c",
        "../AppKernel/src/common/internal.h",
        "../AppKernel/src/common/log.c",
        "../AppKernel/src/common/resource.c",
        "../AppKernel/src/common/status.c",
        "../AppKernel/src/data/batch.c",
        "../AppKernel/src/data/batch.h",
        "../AppKernel/src/data/probe.c",
        "../AppKernel/src/data/probe.h",
        "../AppKernel/src/data/read.c",
        "../AppKernel/src/data/read.h",
        "../AppKernel/src/data/tuning.c",
        "../AppKernel/src/data/tuning.h",
        "../AppKernel/src/data/write.c",
        "../AppKernel/src/data/write.h",
        "../AppKernel/src/data/write_event.c",
        "../AppKernel/src/data/write_event.h",
        "../AppKernel/src/disk/disk.c",
        "../AppKernel/src/disk/disk.h",
        "../AppKernel/src/disk/gate.c",
        "../AppKernel/src/event/event.c",
        "../AppKernel/src/event/event.h",
        "../AppKernel/src/handle/handle.c",
        "../AppKernel/src/handle/handle.h",
        "../AppKernel/src/pool/queue.c",
        "../AppKernel/src/pool/queue.h",
        "../AppKernel/src/protocol/control.c",
        "../AppKernel/src/protocol/disk.c",
        "../AppKernel/src/protocol/message.c",
        "../AppKernel/src/protocol/protocol.h",
        "../AppKernel/src/session/session.c",
        "../AppKernel/src/session/session.h",
        "../shared/yumedisk_proto.h",
    ] {
        println!("cargo:rerun-if-changed={}", path);
    }

    cc::Build::new()
        .include("../AppKernel/include")
        .include("../AppKernel/src")
        .include("../shared")
        .define("AK_BUILD_DLL", None)
        .define("WIN32_LEAN_AND_MEAN", None)
        .define("NOMINMAX", None)
        .std("c11")
        .flag_if_supported("/utf-8")
        .files([
            "../AppKernel/src/appkernel.c",
            "../AppKernel/src/common/log.c",
            "../AppKernel/src/common/resource.c",
            "../AppKernel/src/common/status.c",
            "../AppKernel/src/data/batch.c",
            "../AppKernel/src/data/probe.c",
            "../AppKernel/src/data/read.c",
            "../AppKernel/src/data/tuning.c",
            "../AppKernel/src/data/write.c",
            "../AppKernel/src/data/write_event.c",
            "../AppKernel/src/disk/disk.c",
            "../AppKernel/src/disk/gate.c",
            "../AppKernel/src/event/event.c",
            "../AppKernel/src/handle/handle.c",
            "../AppKernel/src/pool/queue.c",
            "../AppKernel/src/protocol/control.c",
            "../AppKernel/src/protocol/disk.c",
            "../AppKernel/src/protocol/message.c",
            "../AppKernel/src/session/session.c",
        ])
        .compile("appkernel");

    println!(
        "cargo:rustc-link-search=native={}",
        std::env::var("OUT_DIR").expect("OUT_DIR should exist")
    );
    println!("cargo:rustc-link-lib=static=appkernel");
    println!("cargo:rustc-link-lib=setupapi");
}
