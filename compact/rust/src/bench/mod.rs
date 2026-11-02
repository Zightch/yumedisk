//! 点对点压缩基准座子。
//!
//! 座子只调用 [`crate::codec`] 和 [`crate::policy`]，不启动 server、不建连接。
//! 弱网用时间模型代替真实链路：`编码 + 传输 + RTT + 解码`。

mod corpus;
mod link;
mod measure;
mod replay;
mod report;
mod stats;

pub use corpus::{
    Sample, SampleClass, default_sizes, generate_corpus, generate_sample, load_corpus_dir,
    write_corpus_dir,
};
pub use link::{LinkProfile, break_even_bps, link_profiles};
pub use measure::{
    Candidate, CandidateMeasurement, SampleMeasurement, run_matrix, summarize_policy,
};
pub use replay::{ReplayReport, run_replay};
pub use report::{
    BenchConfig, BenchReport, CandidateResult, PolicySummary, Regression, build_report,
    compare_reports,
};
pub use stats::Stats;
