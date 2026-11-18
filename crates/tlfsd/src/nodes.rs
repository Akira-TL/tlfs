use std::collections::HashMap;
use std::ffi::OsStr;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, OwnedFd};
use std::path::Path;
use std::sync::{Arc, Weak};

use fuser::{BackingId, INodeNo};
use rustix::fs::{AtFlags, Mode, OFlags, Stat, openat, statat};
use rustix::io::Errno;

pub const ROOT: u64 = INodeNo::ROOT.0;

pub struct Node {
    pub fd: Arc<OwnedFd>,
    key: (u64, u64),
    lookups: u64,
    backing: Weak<BackingId>,
}

pub struct Nodes {
    by_ino: HashMap<u64, Node>,
    by_key: HashMap<(u64, u64), u64>,
    next_ino: u64,
}

pub fn proc_path(fd: BorrowedFd<'_>) -> String {
    format!("/proc/self/fd/{}", fd.as_raw_fd())
}

pub fn stat_fd(fd: BorrowedFd<'_>) -> Result<Stat, Errno> {
    statat(fd, "", AtFlags::EMPTY_PATH | AtFlags::SYMLINK_NOFOLLOW)
}

fn key_of(stat: &Stat) -> (u64, u64) {
    (stat.st_dev, stat.st_ino)
}

impl Nodes {
    pub fn open(root: &Path) -> Result<Self, Errno> {
        let fd = rustix::fs::open(root, OFlags::PATH | OFlags::DIRECTORY | OFlags::CLOEXEC, Mode::empty())?;
        let key = key_of(&stat_fd(fd.as_fd())?);
        let root_node = Node { fd: Arc::new(fd), key, lookups: 1, backing: Weak::new() };
        Ok(Self {
            by_ino: HashMap::from([(ROOT, root_node)]),
            by_key: HashMap::from([(key, ROOT)]),
            next_ino: ROOT + 1,
        })
    }

    pub fn fd(&self, ino: u64) -> Result<Arc<OwnedFd>, Errno> {
        self.by_ino.get(&ino).map(|node| Arc::clone(&node.fd)).ok_or(Errno::STALE)
    }

    pub fn lookup(&mut self, parent: u64, name: &OsStr) -> Result<(u64, Stat), Errno> {
        let parent_fd = self.fd(parent)?;
        let fd = openat(parent_fd.as_fd(), name, OFlags::PATH | OFlags::NOFOLLOW | OFlags::CLOEXEC, Mode::empty())?;
        let stat = stat_fd(fd.as_fd())?;
        let key = key_of(&stat);
        if let Some(&ino) = self.by_key.get(&key)
            && let Some(node) = self.by_ino.get_mut(&ino)
        {
            node.lookups += 1;
            return Ok((ino, stat));
        }
        let ino = self.next_ino;
        self.next_ino += 1;
        self.by_ino.insert(ino, Node { fd: Arc::new(fd), key, lookups: 1, backing: Weak::new() });
        self.by_key.insert(key, ino);
        Ok((ino, stat))
    }

    pub fn forget(&mut self, ino: u64, count: u64) {
        if ino == ROOT {
            return;
        }
        let Some(node) = self.by_ino.get_mut(&ino) else { return };
        node.lookups = node.lookups.saturating_sub(count);
        if node.lookups == 0 {
            let key = node.key;
            self.by_ino.remove(&ino);
            if self.by_key.get(&key) == Some(&ino) {
                self.by_key.remove(&key);
            }
        }
    }

    pub fn ino_of(&self, stat: &Stat) -> Option<u64> {
        self.by_key.get(&key_of(stat)).copied()
    }

    pub fn backing(&self, ino: u64) -> Option<Arc<BackingId>> {
        self.by_ino.get(&ino).and_then(|node| node.backing.upgrade())
    }

    pub fn set_backing(&mut self, ino: u64, backing: &Arc<BackingId>) {
        if let Some(node) = self.by_ino.get_mut(&ino) {
            node.backing = Arc::downgrade(backing);
        }
    }
}
