mod history;
mod merge;
mod store;
pub mod text;

pub use history::{Applied, Conflict, EditError, Engine, ManagedFile, Origin, Replace, Take, VersionInfo, Writer};
pub use store::{EngineFlush, Flush, StoreError};
