mod history;
mod merge;
pub mod text;

pub use history::{Applied, Conflict, EditError, Engine, ManagedFile, Origin, Replace, Take, VersionInfo, Writer};
