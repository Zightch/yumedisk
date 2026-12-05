fn main() {
    for path in [
        "../AppKernel/include/appkernel.h",
        "../AppKernel/src/appkernel.c",
        "../AppKernel/src/common/memory.c",
        "../AppKernel/src/common/status.c",
        "../AppKernel/src/disk/event/event.c",
        "../AppKernel/src/disk/handle/handle.c",
        "../AppKernel/src/disk/handle/handle.h",
        "../AppKernel/src/disk/lifecycle/lifecycle.c",
        "../AppKernel/src/disk/read/batch/batch.c",
        "../AppKernel/src/disk/read/worker/worker.c",
        "../AppKernel/src/disk/state/state.c",
        "../AppKernel/src/disk/worker/worker.c",
        "../AppKernel/src/disk/write/slot/batch.c",
        "../AppKernel/src/disk/write/slot/batch.h",
        "../AppKernel/src/disk/write/slot/finalize.c",
        "../AppKernel/src/disk/write/slot/finalize.h",
        "../AppKernel/src/disk/write/slot/slot.h",
        "../AppKernel/src/disk/write/slot/stage.c",
        "../AppKernel/src/disk/write/slot/stage.h",
        "../AppKernel/src/disk/write/slot/tuning.c",
        "../AppKernel/src/disk/write/slot/tuning.h",
        "../AppKernel/src/disk/write/track/track.c",
        "../AppKernel/src/disk/write/worker/worker.c",
        "../AppKernel/src/event/event.c",
        "../AppKernel/src/protocol/control/control.c",
        "../AppKernel/src/protocol/disk/disk.c",
        "../AppKernel/src/protocol/message/message.c",
        "../AppKernel/src/session/session.c",
        "../AppKernel/src/session/session.h",
        "../AppKernel/src/session/session_handle.c",
        "../AppKernel/src/session/session_handle.h",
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
        .files([
            "../AppKernel/src/appkernel.c",
            "../AppKernel/src/common/memory.c",
            "../AppKernel/src/common/status.c",
            "../AppKernel/src/disk/event/event.c",
            "../AppKernel/src/disk/handle/handle.c",
            "../AppKernel/src/disk/lifecycle/lifecycle.c",
            "../AppKernel/src/disk/read/batch/batch.c",
            "../AppKernel/src/disk/read/worker/worker.c",
            "../AppKernel/src/disk/state/state.c",
            "../AppKernel/src/disk/worker/worker.c",
            "../AppKernel/src/disk/write/slot/batch.c",
            "../AppKernel/src/disk/write/slot/finalize.c",
            "../AppKernel/src/disk/write/slot/stage.c",
            "../AppKernel/src/disk/write/slot/tuning.c",
            "../AppKernel/src/disk/write/track/track.c",
            "../AppKernel/src/disk/write/worker/worker.c",
            "../AppKernel/src/event/event.c",
            "../AppKernel/src/protocol/control/control.c",
            "../AppKernel/src/protocol/disk/disk.c",
            "../AppKernel/src/protocol/message/message.c",
            "../AppKernel/src/session/session.c",
            "../AppKernel/src/session/session_handle.c",
        ])
        .compile("appkernel");

    println!(
        "cargo:rustc-link-search=native={}",
        std::env::var("OUT_DIR").expect("OUT_DIR should exist")
    );
    println!("cargo:rustc-link-lib=static=appkernel");
    println!("cargo:rustc-link-lib=setupapi");
}
