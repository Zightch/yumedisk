//! 诊断用阻塞点。
//!
//! 这是一项框架能力，不是某次联调的临时补丁：调用点在产品代码里按需插入，
//! 未配置时只做一次静态判断就返回。
//!
//! 配置（环境变量，进程启动时读取一次）：
//! - `YDDR_HOLD_POINT`：匹配的阻塞点名字（子串匹配）。未设置则不阻塞。
//! - `YDDR_HOLD_MS`：每次命中的阻塞时长，毫秒，默认 1000。
//! - `YDDR_HOLD_COUNT`：最多阻塞多少次，0 表示不限，默认 0。
//!
//! 例：`YDDR_HOLD_POINT=network.write YDDR_HOLD_MS=1000 YDDR_HOLD_COUNT=8`。

use std::sync::OnceLock;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;
use std::time::Duration;

struct HoldConfig {
    point: String,
    duration: Duration,
    limit: usize,
}

fn config() -> Option<&'static HoldConfig> {
    static CONFIG: OnceLock<Option<HoldConfig>> = OnceLock::new();
    CONFIG
        .get_or_init(|| {
            let point = std::env::var("YDDR_HOLD_POINT").ok()?;
            if point.is_empty() {
                return None;
            }
            let duration_ms = std::env::var("YDDR_HOLD_MS")
                .ok()
                .and_then(|value| value.parse::<u64>().ok())
                .unwrap_or(1000);
            let limit = std::env::var("YDDR_HOLD_COUNT")
                .ok()
                .and_then(|value| value.parse::<usize>().ok())
                .unwrap_or(0);
            Some(HoldConfig {
                point,
                duration: Duration::from_millis(duration_ms),
                limit,
            })
        })
        .as_ref()
}

static HELD_COUNT: AtomicUsize = AtomicUsize::new(0);

/// 阻塞点是否已配置（供调用点做便宜的分支判断）。
pub fn hold_enabled() -> bool {
    config().is_some()
}

/// 在 `point` 上按配置阻塞。未配置、名字不匹配或次数用完时立即返回。
pub fn hold(point: &str) {
    let Some(config) = config() else {
        return;
    };
    if !point.contains(config.point.as_str()) {
        return;
    }
    if config.limit != 0 {
        let held = HELD_COUNT.fetch_add(1, Ordering::AcqRel);
        if held >= config.limit {
            return;
        }
    }
    std::thread::sleep(config.duration);
}
