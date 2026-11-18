use std::collections::HashMap;
use std::ffi::OsString;
use std::os::fd::OwnedFd;
use std::sync::Arc;

use fuser::{BackingId, FileType};
use tlfs_engine::Writer;

pub struct DirEntry {
    pub ino: u64,
    pub kind: FileType,
    pub name: OsString,
}

pub enum Handle {
    File { fd: Arc<OwnedFd>, _backing: Option<Arc<BackingId>>, saver: Option<Writer> },
    Dir { fd: Arc<OwnedFd>, entries: Arc<Vec<DirEntry>> },
}

#[derive(Default)]
pub struct Handles {
    open: HashMap<u64, Handle>,
    next: u64,
}

impl Handles {
    pub fn insert(&mut self, handle: Handle) -> u64 {
        self.next += 1;
        self.open.insert(self.next, handle);
        self.next
    }

    pub fn file(&self, fh: u64) -> Option<Arc<OwnedFd>> {
        match self.open.get(&fh) {
            Some(Handle::File { fd, .. }) => Some(Arc::clone(fd)),
            _ => None,
        }
    }

    pub fn dir(&self, fh: u64) -> Option<(Arc<OwnedFd>, Arc<Vec<DirEntry>>)> {
        match self.open.get(&fh) {
            Some(Handle::Dir { fd, entries }) => Some((Arc::clone(fd), Arc::clone(entries))),
            _ => None,
        }
    }

    pub fn remove(&mut self, fh: u64) -> Option<Writer> {
        match self.open.remove(&fh) {
            Some(Handle::File { saver, .. }) => saver,
            _ => None,
        }
    }
}
