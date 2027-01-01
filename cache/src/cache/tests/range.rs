use super::*;
use std::sync::mpsc;

// Hold a prior write to the last block in flight. A split foreground request
// can submit its prefix but cannot replace that last block until we release it.
fn check_visibility(fill: bool) {
    const BLOCK: usize = 4096;
    const SPLIT: usize = 65536;
    let gate = Arc::new(ManualGateController::new());
    open_all_hooks_except(&gate, HookPoint::BeforeRightWrite);
    let config = test_config(BLOCK as u32);
    let lower = MemoryByteIo::from_bytes(BLOCK as u32, vec![0; SPLIT + 2 * BLOCK]);
    let cache =
        Arc::new(Cache::new_for_test(config, lower, TestHooks::with_gate(gate.clone())).unwrap());
    let io = cache.byteio();
    io.write_at(SPLIT as u64, &[1; BLOCK]).unwrap();
    let first = gate.wait_until_reached(HookPoint::BeforeRightWrite, 1, Duration::from_secs(2));
    let writer = io.clone();
    let writing = thread::spawn(move || {
        if fill {
            writer.fill_range(0, (SPLIT + BLOCK) as u64, 7)
        } else {
            writer.write_at(0, &vec![7; SPLIT + BLOCK])
        }
    });
    let deadline = std::time::Instant::now() + Duration::from_secs(2);
    let prefix = loop {
        if cache
            .runtime
            .state
            .lock()
            .unwrap()
            .flush
            .has_overlap(SPLIT as u64 - 1, SPLIT as u64)
        {
            break true;
        }
        if std::time::Instant::now() >= deadline {
            break false;
        }
        thread::yield_now();
    };
    let barrier = cache.flush_all(Duration::ZERO);
    let reader = io.clone();
    let (tx, rx) = mpsc::channel();
    let reading = thread::spawn(move || {
        let mut pair = [0; 2];
        reader.read_at((SPLIT - 1) as u64, &mut pair).unwrap();
        tx.send(pair).unwrap();
    });
    let early = rx.recv_timeout(Duration::from_millis(150));
    gate.open(HookPoint::BeforeRightWrite);
    writing.join().unwrap().unwrap();
    reading.join().unwrap();
    assert!(
        first && prefix,
        "did not reach both controlled writes: {first} {prefix}"
    );
    assert_eq!(barrier, Err(Status::IoError));
    let observed = early.unwrap_or_else(|_| rx.recv().unwrap());
    assert_eq!(observed, [7, 7], "observed a partial request");
    io.flush().unwrap();
}

#[test]
fn fill_is_visible_as_one_range() {
    check_visibility(true);
}

#[test]
fn write_is_visible_as_one_range() {
    check_visibility(false);
}
