//! Payload classification, feature extraction and the frozen static table.
//!
//! The codec uses these rules to choose a compression code. They only inspect
//! the bytes already in memory.

pub mod classify;
pub mod features;
mod static_table;

#[cfg(feature = "bench")]
pub use classify::{PayloadClass, classify};
#[cfg(feature = "bench")]
pub use features::{FeatureClass, PayloadFeatures, feature_class_of};
pub use features::{analyze, classify_feature};
pub use static_table::static_code;

pub(crate) use classify::classify_mixed;
pub(crate) use static_table::{STATIC_GBPS_ONE};
