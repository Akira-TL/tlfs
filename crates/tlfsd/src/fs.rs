use std::ffi::{OsStr, OsString};
use std::os::fd::{AsFd, OwnedFd};
use std::os::unix::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use fuser::{
    AccessFlags, Errno, FileAttr, FileHandle, Filesystem, FopenFlags, Generation, INodeNo, InitFlags, KernelConfig,
    LockOwner, OpenFlags, RenameFlags, ReplyAttr, ReplyCreate, ReplyData, ReplyDirectory, ReplyEmpty, ReplyEntry,
    ReplyOpen, ReplyStatfs, ReplyWrite, ReplyXattr, Request, TimeOrNow, WriteFlags,
};
use rustix::fs::{AtFlags, Mode, OFlags, Timespec, Timestamps};

use tlfs_proto::CONTROL_DIR;

use crate::attr;
use crate::handles::{DirEntry, Handle, Handles};
use crate::identity;
use crate::nodes::{self, Nodes};
use tlfs_engine::Writer;

const TTL: Duration = Duration::from_secs(1);

type Result<T> = std::result::Result<T, Errno>;

fn is_control(parent: INodeNo, name: &OsStr) -> bool {
    parent == INodeNo::ROOT && name == CONTROL_DIR
}

fn saver_of(req: &Request) -> Writer {
    identity::writer(req.uid(), req.pid(), None)
}

fn errno(err: rustix::io::Errno) -> Errno {
    Errno::from_i32(err.raw_os_error())
}

fn timespec(time: Option<TimeOrNow>) -> Timespec {
    match time {
        None => Timespec { tv_sec: 0, tv_nsec: rustix::fs::UTIME_OMIT },
        Some(TimeOrNow::Now) => Timespec { tv_sec: 0, tv_nsec: rustix::fs::UTIME_NOW },
        Some(TimeOrNow::SpecificTime(time)) => {
            let since = time.duration_since(UNIX_EPOCH).unwrap_or_default();
            Timespec { tv_sec: since.as_secs() as i64, tv_nsec: since.subsec_nanos() as _ }
        }
    }
}

struct AttrChange {
    mode: Option<u32>,
    uid: Option<u32>,
    gid: Option<u32>,
    size: Option<u64>,
    atime: Option<TimeOrNow>,
    mtime: Option<TimeOrNow>,
    fh: Option<FileHandle>,
}

pub trait SaveHook: Send + Sync {
    fn saved(&self, path: &str, writer: Writer);
    fn sync(&self) -> std::io::Result<()>;
}

pub type Hook = Arc<OnceLock<Arc<dyn SaveHook>>>;

pub struct Tlfs {
    nodes: Arc<Mutex<Nodes>>,
    hook: Hook,
    root: PathBuf,
    handles: Mutex<Handles>,
    passthrough: bool,
    root_daemon: bool,
}

impl Tlfs {
    pub fn new(backing: &Path, passthrough: bool) -> std::result::Result<Self, rustix::io::Errno> {
        Ok(Self {
            nodes: Arc::new(Mutex::new(Nodes::open(backing)?)),
            hook: Arc::new(OnceLock::new()),
            root: backing.to_path_buf(),
            handles: Mutex::new(Handles::default()),
            passthrough,
            root_daemon: rustix::process::geteuid().is_root(),
        })
    }

    pub fn save_hook(&self) -> Hook {
        Arc::clone(&self.hook)
    }

    fn path_of(&self, ino: INodeNo, name: Option<&OsStr>) -> Option<String> {
        let fd = self.fd(ino).ok()?;
        let target = rustix::fs::readlink(nodes::proc_path(fd.as_fd()), Vec::new()).ok()?;
        let mut path = PathBuf::from(OsStr::from_bytes(target.as_bytes()));
        if let Some(name) = name {
            path.push(name);
        }
        let relative = path.strip_prefix(&self.root).ok()?;
        Some(relative.to_str()?.to_owned())
    }

    fn report(&self, ino: INodeNo, name: Option<&OsStr>, saver: Writer) {
        if let Some(hook) = self.hook.get()
            && let Some(path) = self.path_of(ino, name)
            && !path.is_empty()
        {
            hook.saved(&path, saver);
        }
    }

    pub fn shared_nodes(&self) -> Arc<Mutex<Nodes>> {
        Arc::clone(&self.nodes)
    }

    fn nodes(&self) -> MutexGuard<'_, Nodes> {
        self.nodes.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn handles(&self) -> MutexGuard<'_, Handles> {
        self.handles.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn fd(&self, ino: INodeNo) -> Result<Arc<OwnedFd>> {
        self.nodes().fd(ino.0).map_err(errno)
    }

    fn entry(&self, parent: INodeNo, name: &OsStr) -> Result<FileAttr> {
        let (ino, stat) = self.nodes().lookup(parent.0, name).map_err(errno)?;
        Ok(attr::from_stat(ino, &stat))
    }

    fn getattr_of(&self, ino: INodeNo) -> Result<FileAttr> {
        let fd = self.fd(ino)?;
        let stat = nodes::stat_fd(fd.as_fd()).map_err(errno)?;
        Ok(attr::from_stat(ino.0, &stat))
    }

    fn give_to_caller(&self, req: &Request, parent: INodeNo, name: &OsStr) -> Result<()> {
        if !self.root_daemon {
            return Ok(());
        }
        let parent_fd = self.fd(parent)?;
        rustix::fs::chownat(
            parent_fd.as_fd(),
            name,
            Some(rustix::fs::Uid::from_raw(req.uid())),
            Some(rustix::fs::Gid::from_raw(req.gid())),
            AtFlags::SYMLINK_NOFOLLOW,
        )
        .map_err(errno)
    }

    fn reopen(&self, ino: INodeNo, flags: OFlags) -> Result<OwnedFd> {
        let fd = self.fd(ino)?;
        rustix::fs::open(nodes::proc_path(fd.as_fd()), flags | OFlags::CLOEXEC, Mode::empty()).map_err(errno)
    }

    fn backing_for(
        &self,
        ino: INodeNo,
        register: impl Fn(&OwnedFd) -> std::io::Result<fuser::BackingId>,
    ) -> Option<Arc<fuser::BackingId>> {
        if !self.passthrough {
            return None;
        }
        if let Some(backing) = self.nodes().backing(ino.0) {
            return Some(backing);
        }
        let file = self.reopen(ino, OFlags::RDWR).or_else(|_| self.reopen(ino, OFlags::RDONLY)).ok()?;
        match register(&file) {
            Ok(id) => {
                let backing = Arc::new(id);
                self.nodes().set_backing(ino.0, &backing);
                Some(backing)
            }
            Err(err) => {
                eprintln!("tlfsd: passthrough unavailable for inode {}: {err}", ino.0);
                None
            }
        }
    }

    fn open_flags(flags: i32) -> OFlags {
        OFlags::from_bits_retain(flags as u32) & !(OFlags::CREATE | OFlags::EXCL | OFlags::NOCTTY)
    }

    fn setattr_inner(&self, ino: INodeNo, change: AttrChange) -> Result<FileAttr> {
        let AttrChange { mode, uid, gid, size, atime, mtime, fh } = change;
        let fd = self.fd(ino)?;
        let path = nodes::proc_path(fd.as_fd());
        if let Some(mode) = mode {
            rustix::fs::chmod(&path, Mode::from_raw_mode(mode)).map_err(errno)?;
        }
        if uid.is_some() || gid.is_some() {
            rustix::fs::chownat(
                fd.as_fd(),
                "",
                uid.map(rustix::fs::Uid::from_raw),
                gid.map(rustix::fs::Gid::from_raw),
                AtFlags::EMPTY_PATH | AtFlags::SYMLINK_NOFOLLOW,
            )
            .map_err(errno)?;
        }
        if let Some(size) = size {
            match fh.and_then(|fh| self.handles().file(fh.0)) {
                Some(file) => rustix::fs::ftruncate(file.as_fd(), size).map_err(errno)?,
                None => rustix::fs::ftruncate(self.reopen(ino, OFlags::WRONLY)?, size).map_err(errno)?,
            }
        }
        if atime.is_some() || mtime.is_some() {
            let times = Timestamps { last_access: timespec(atime), last_modification: timespec(mtime) };
            rustix::fs::utimensat(rustix::fs::CWD, &path, &times, AtFlags::empty()).map_err(errno)?;
        }
        self.getattr_of(ino)
    }

    fn read_dir(&self, ino: INodeNo) -> Result<(Arc<OwnedFd>, Vec<DirEntry>)> {
        let fd = Arc::new(self.reopen(ino, OFlags::RDONLY | OFlags::DIRECTORY)?);
        let mut dir = rustix::fs::Dir::read_from(fd.as_fd()).map_err(errno)?;
        let mut entries = Vec::new();
        while let Some(entry) = dir.read() {
            let entry = entry.map_err(errno)?;
            if is_control(ino, OsStr::from_bytes(entry.file_name().to_bytes())) {
                continue;
            }
            entries.push(DirEntry {
                ino: entry.ino(),
                kind: attr::kind(entry.file_type().as_raw_mode()),
                name: OsString::from(OsStr::from_bytes(entry.file_name().to_bytes())),
            });
        }
        Ok((fd, entries))
    }

    fn xattr_path(&self, ino: INodeNo) -> Result<String> {
        let fd = self.fd(ino)?;
        let stat = nodes::stat_fd(fd.as_fd()).map_err(errno)?;
        if attr::kind(stat.st_mode) == fuser::FileType::Symlink {
            return Err(Errno::ENOTSUP);
        }
        Ok(nodes::proc_path(fd.as_fd()))
    }
}

fn reply_xattr(reply: ReplyXattr, size: u32, data: Result<Vec<u8>>) {
    match data {
        Err(err) => reply.error(err),
        Ok(data) if size == 0 => reply.size(data.len() as u32),
        Ok(data) if data.len() > size as usize => reply.error(Errno::ERANGE),
        Ok(data) => reply.data(&data),
    }
}

fn read_xattr(read: impl Fn(&mut [u8]) -> rustix::io::Result<usize>) -> Result<Vec<u8>> {
    let mut buf = vec![0; 4096];
    loop {
        match read(&mut buf) {
            Ok(len) => {
                buf.truncate(len);
                return Ok(buf);
            }
            Err(rustix::io::Errno::RANGE) if buf.len() < 1 << 20 => buf.resize(buf.len() * 4, 0),
            Err(err) => return Err(errno(err)),
        }
    }
}

impl Filesystem for Tlfs {
    fn init(&mut self, _req: &Request, config: &mut KernelConfig) -> std::io::Result<()> {
        if self.passthrough
            && (config.add_capabilities(InitFlags::FUSE_PASSTHROUGH).is_err() || config.set_max_stack_depth(1).is_err())
        {
            eprintln!("tlfsd: kernel does not offer passthrough, reads and writes go through the daemon");
            self.passthrough = false;
        }
        Ok(())
    }

    fn lookup(&self, _req: &Request, parent: INodeNo, name: &OsStr, reply: ReplyEntry) {
        if is_control(parent, name) {
            return reply.error(Errno::ENOENT);
        }
        match self.entry(parent, name) {
            Ok(attr) => reply.entry(&TTL, &attr, Generation(0)),
            Err(err) => reply.error(err),
        }
    }

    fn forget(&self, _req: &Request, ino: INodeNo, nlookup: u64) {
        self.nodes().forget(ino.0, nlookup);
    }

    fn getattr(&self, _req: &Request, ino: INodeNo, _fh: Option<FileHandle>, reply: ReplyAttr) {
        match self.getattr_of(ino) {
            Ok(attr) => reply.attr(&TTL, &attr),
            Err(err) => reply.error(err),
        }
    }

    fn setattr(
        &self,
        _req: &Request,
        ino: INodeNo,
        mode: Option<u32>,
        uid: Option<u32>,
        gid: Option<u32>,
        size: Option<u64>,
        atime: Option<TimeOrNow>,
        mtime: Option<TimeOrNow>,
        _ctime: Option<SystemTime>,
        fh: Option<FileHandle>,
        _crtime: Option<SystemTime>,
        _chgtime: Option<SystemTime>,
        _bkuptime: Option<SystemTime>,
        _flags: Option<fuser::BsdFileFlags>,
        reply: ReplyAttr,
    ) {
        match self.setattr_inner(ino, AttrChange { mode, uid, gid, size, atime, mtime, fh }) {
            Ok(attr) => reply.attr(&TTL, &attr),
            Err(err) => reply.error(err),
        }
    }

    fn readlink(&self, _req: &Request, ino: INodeNo, reply: ReplyData) {
        let result = self.fd(ino).and_then(|fd| rustix::fs::readlinkat(fd.as_fd(), "", Vec::new()).map_err(errno));
        match result {
            Ok(target) => reply.data(target.as_bytes()),
            Err(err) => reply.error(err),
        }
    }

    fn mknod(&self, req: &Request, parent: INodeNo, name: &OsStr, mode: u32, umask: u32, rdev: u32, reply: ReplyEntry) {
        if is_control(parent, name) {
            return reply.error(Errno::EPERM);
        }
        let result = self.fd(parent).and_then(|parent_fd| {
            rustix::fs::mknodat(
                parent_fd.as_fd(),
                name,
                rustix::fs::FileType::from_raw_mode(mode),
                Mode::from_raw_mode(mode & !umask),
                rdev as u64,
            )
            .map_err(errno)?;
            self.give_to_caller(req, parent, name)?;
            self.entry(parent, name)
        });
        match result {
            Ok(attr) => reply.entry(&TTL, &attr, Generation(0)),
            Err(err) => reply.error(err),
        }
    }

    fn mkdir(&self, req: &Request, parent: INodeNo, name: &OsStr, mode: u32, umask: u32, reply: ReplyEntry) {
        if is_control(parent, name) {
            return reply.error(Errno::EPERM);
        }
        let result = self.fd(parent).and_then(|parent_fd| {
            rustix::fs::mkdirat(parent_fd.as_fd(), name, Mode::from_raw_mode(mode & !umask)).map_err(errno)?;
            self.give_to_caller(req, parent, name)?;
            self.entry(parent, name)
        });
        match result {
            Ok(attr) => reply.entry(&TTL, &attr, Generation(0)),
            Err(err) => reply.error(err),
        }
    }

    fn unlink(&self, _req: &Request, parent: INodeNo, name: &OsStr, reply: ReplyEmpty) {
        if is_control(parent, name) {
            return reply.error(Errno::EPERM);
        }
        let result =
            self.fd(parent).and_then(|fd| rustix::fs::unlinkat(fd.as_fd(), name, AtFlags::empty()).map_err(errno));
        match result {
            Ok(()) => reply.ok(),
            Err(err) => reply.error(err),
        }
    }

    fn rmdir(&self, _req: &Request, parent: INodeNo, name: &OsStr, reply: ReplyEmpty) {
        if is_control(parent, name) {
            return reply.error(Errno::EPERM);
        }
        let result =
            self.fd(parent).and_then(|fd| rustix::fs::unlinkat(fd.as_fd(), name, AtFlags::REMOVEDIR).map_err(errno));
        match result {
            Ok(()) => reply.ok(),
            Err(err) => reply.error(err),
        }
    }

    fn symlink(&self, req: &Request, parent: INodeNo, link_name: &OsStr, target: &Path, reply: ReplyEntry) {
        if is_control(parent, link_name) {
            return reply.error(Errno::EPERM);
        }
        let result = self.fd(parent).and_then(|parent_fd| {
            rustix::fs::symlinkat(target, parent_fd.as_fd(), link_name).map_err(errno)?;
            self.give_to_caller(req, parent, link_name)?;
            self.entry(parent, link_name)
        });
        match result {
            Ok(attr) => reply.entry(&TTL, &attr, Generation(0)),
            Err(err) => reply.error(err),
        }
    }

    fn rename(
        &self,
        req: &Request,
        parent: INodeNo,
        name: &OsStr,
        newparent: INodeNo,
        newname: &OsStr,
        flags: RenameFlags,
        reply: ReplyEmpty,
    ) {
        if is_control(parent, name) || is_control(newparent, newname) {
            return reply.error(Errno::EPERM);
        }
        let result = self.fd(parent).and_then(|from| {
            let to = self.fd(newparent)?;
            rustix::fs::renameat_with(
                from.as_fd(),
                name,
                to.as_fd(),
                newname,
                rustix::fs::RenameFlags::from_bits_retain(flags.bits()),
            )
            .map_err(errno)
        });
        match result {
            Ok(()) => {
                reply.ok();
                self.report(newparent, Some(newname), saver_of(req));
            }
            Err(err) => reply.error(err),
        }
    }

    fn link(&self, _req: &Request, ino: INodeNo, newparent: INodeNo, newname: &OsStr, reply: ReplyEntry) {
        if is_control(newparent, newname) {
            return reply.error(Errno::EPERM);
        }
        let result = self.fd(ino).and_then(|fd| {
            let to = self.fd(newparent)?;
            rustix::fs::linkat(
                rustix::fs::CWD,
                nodes::proc_path(fd.as_fd()),
                to.as_fd(),
                newname,
                AtFlags::SYMLINK_FOLLOW,
            )
            .map_err(errno)?;
            self.entry(newparent, newname)
        });
        match result {
            Ok(attr) => reply.entry(&TTL, &attr, Generation(0)),
            Err(err) => reply.error(err),
        }
    }

    fn open(&self, req: &Request, ino: INodeNo, flags: OpenFlags, reply: ReplyOpen) {
        let file = match self.reopen(ino, Self::open_flags(flags.0)) {
            Ok(file) => Arc::new(file),
            Err(err) => return reply.error(err),
        };
        let backing = self.backing_for(ino, |fd| reply.open_backing(fd));
        let writes = flags.0 & rustix::fs::OFlags::ACCMODE.bits() as i32 != rustix::fs::OFlags::RDONLY.bits() as i32;
        let saver = writes.then(|| saver_of(req));
        let fh = self.handles().insert(Handle::File { fd: file, _backing: backing.clone(), saver });
        match backing {
            Some(backing) => reply.opened_passthrough(FileHandle(fh), FopenFlags::empty(), &backing),
            None => reply.opened(FileHandle(fh), FopenFlags::empty()),
        }
    }

    fn read(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        size: u32,
        _flags: OpenFlags,
        _lock_owner: Option<LockOwner>,
        reply: ReplyData,
    ) {
        let Some(file) = self.handles().file(fh.0) else { return reply.error(Errno::EBADF) };
        let mut buf = vec![0; size as usize];
        match rustix::io::pread(file.as_fd(), &mut buf, offset) {
            Ok(len) => reply.data(&buf[..len]),
            Err(err) => reply.error(errno(err)),
        }
    }

    fn write(
        &self,
        _req: &Request,
        _ino: INodeNo,
        fh: FileHandle,
        offset: u64,
        data: &[u8],
        _write_flags: WriteFlags,
        _flags: OpenFlags,
        _lock_owner: Option<LockOwner>,
        reply: ReplyWrite,
    ) {
        let Some(file) = self.handles().file(fh.0) else { return reply.error(Errno::EBADF) };
        match rustix::io::pwrite(file.as_fd(), data, offset) {
            Ok(len) => reply.written(len as u32),
            Err(err) => reply.error(errno(err)),
        }
    }

    fn flush(&self, _req: &Request, _ino: INodeNo, _fh: FileHandle, _lock_owner: LockOwner, reply: ReplyEmpty) {
        reply.ok();
    }

    fn release(
        &self,
        _req: &Request,
        ino: INodeNo,
        fh: FileHandle,
        _flags: OpenFlags,
        _lock_owner: Option<LockOwner>,
        _flush: bool,
        reply: ReplyEmpty,
    ) {
        let saver = self.handles().remove(fh.0);
        reply.ok();
        if let Some(saver) = saver {
            self.report(ino, None, saver);
        }
    }

    fn fsync(&self, req: &Request, ino: INodeNo, fh: FileHandle, datasync: bool, reply: ReplyEmpty) {
        let Some(file) = self.handles().file(fh.0) else { return reply.error(Errno::EBADF) };
        let result = if datasync { rustix::fs::fdatasync(file.as_fd()) } else { rustix::fs::fsync(file.as_fd()) };
        if let Err(err) = result {
            return reply.error(errno(err));
        }
        self.report(ino, None, saver_of(req));
        match self.hook.get().map(|hook| hook.sync()) {
            Some(Err(err)) => reply.error(Errno::from(err)),
            _ => reply.ok(),
        }
    }

    fn opendir(&self, _req: &Request, ino: INodeNo, _flags: OpenFlags, reply: ReplyOpen) {
        match self.read_dir(ino) {
            Ok((fd, entries)) => {
                let fh = self.handles().insert(Handle::Dir { fd, entries: Arc::new(entries) });
                reply.opened(FileHandle(fh), FopenFlags::empty());
            }
            Err(err) => reply.error(err),
        }
    }

    fn readdir(&self, _req: &Request, _ino: INodeNo, fh: FileHandle, offset: u64, mut reply: ReplyDirectory) {
        let Some((_, entries)) = self.handles().dir(fh.0) else { return reply.error(Errno::EBADF) };
        for (index, entry) in entries.iter().enumerate().skip(offset as usize) {
            if reply.add(INodeNo(entry.ino), index as u64 + 1, entry.kind, &entry.name) {
                break;
            }
        }
        reply.ok();
    }

    fn releasedir(&self, _req: &Request, _ino: INodeNo, fh: FileHandle, _flags: OpenFlags, reply: ReplyEmpty) {
        self.handles().remove(fh.0);
        reply.ok();
    }

    fn fsyncdir(&self, _req: &Request, _ino: INodeNo, fh: FileHandle, datasync: bool, reply: ReplyEmpty) {
        let Some((fd, _)) = self.handles().dir(fh.0) else { return reply.error(Errno::EBADF) };
        let result = if datasync { rustix::fs::fdatasync(fd.as_fd()) } else { rustix::fs::fsync(fd.as_fd()) };
        match result {
            Ok(()) => reply.ok(),
            Err(err) => reply.error(errno(err)),
        }
    }

    fn statfs(&self, _req: &Request, _ino: INodeNo, reply: ReplyStatfs) {
        let result = self.fd(INodeNo::ROOT).and_then(|fd| rustix::fs::fstatvfs(fd.as_fd()).map_err(errno));
        match result {
            Ok(s) => reply.statfs(
                s.f_blocks,
                s.f_bfree,
                s.f_bavail,
                s.f_files,
                s.f_ffree,
                s.f_bsize as u32,
                s.f_namemax as u32,
                s.f_frsize as u32,
            ),
            Err(err) => reply.error(err),
        }
    }

    fn setxattr(
        &self,
        _req: &Request,
        ino: INodeNo,
        name: &OsStr,
        value: &[u8],
        flags: i32,
        _position: u32,
        reply: ReplyEmpty,
    ) {
        let result = self.xattr_path(ino).and_then(|path| {
            rustix::fs::setxattr(path, name, value, rustix::fs::XattrFlags::from_bits_retain(flags as u32))
                .map_err(errno)
        });
        match result {
            Ok(()) => reply.ok(),
            Err(err) => reply.error(err),
        }
    }

    fn getxattr(&self, _req: &Request, ino: INodeNo, name: &OsStr, size: u32, reply: ReplyXattr) {
        let data =
            self.xattr_path(ino).and_then(|path| read_xattr(|buf| rustix::fs::getxattr(path.as_str(), name, buf)));
        reply_xattr(reply, size, data);
    }

    fn listxattr(&self, _req: &Request, ino: INodeNo, size: u32, reply: ReplyXattr) {
        let data = self.xattr_path(ino).and_then(|path| read_xattr(|buf| rustix::fs::listxattr(path.as_str(), buf)));
        reply_xattr(reply, size, data);
    }

    fn removexattr(&self, _req: &Request, ino: INodeNo, name: &OsStr, reply: ReplyEmpty) {
        let result = self.xattr_path(ino).and_then(|path| rustix::fs::removexattr(path, name).map_err(errno));
        match result {
            Ok(()) => reply.ok(),
            Err(err) => reply.error(err),
        }
    }

    fn access(&self, _req: &Request, ino: INodeNo, mask: AccessFlags, reply: ReplyEmpty) {
        let result = self.fd(ino).and_then(|fd| {
            rustix::fs::accessat(
                rustix::fs::CWD,
                nodes::proc_path(fd.as_fd()),
                rustix::fs::Access::from_bits_retain(mask.bits() as u32),
                AtFlags::empty(),
            )
            .map_err(errno)
        });
        match result {
            Ok(()) => reply.ok(),
            Err(err) => reply.error(err),
        }
    }

    fn create(
        &self,
        req: &Request,
        parent: INodeNo,
        name: &OsStr,
        mode: u32,
        umask: u32,
        flags: i32,
        reply: ReplyCreate,
    ) {
        if is_control(parent, name) {
            return reply.error(Errno::EPERM);
        }
        let created = self.fd(parent).and_then(|parent_fd| {
            let file = rustix::fs::openat(
                parent_fd.as_fd(),
                name,
                OFlags::from_bits_retain(flags as u32) | OFlags::CREATE | OFlags::CLOEXEC,
                Mode::from_raw_mode(mode & !umask),
            )
            .map_err(errno)?;
            self.give_to_caller(req, parent, name)?;
            Ok((file, self.entry(parent, name)?))
        });
        let (file, attr) = match created {
            Ok(created) => created,
            Err(err) => return reply.error(err),
        };
        let backing = self.backing_for(attr.ino, |fd| reply.open_backing(fd));
        let saver = Some(saver_of(req));
        let fh = self.handles().insert(Handle::File { fd: Arc::new(file), _backing: backing.clone(), saver });
        match backing {
            Some(backing) => {
                reply.created_passthrough(&TTL, &attr, Generation(0), FileHandle(fh), FopenFlags::empty(), &backing)
            }
            None => reply.created(&TTL, &attr, Generation(0), FileHandle(fh), FopenFlags::empty()),
        }
    }
}
