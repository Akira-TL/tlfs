use std::collections::HashMap;
use std::io::{BufReader, Read};
use std::os::fd::{AsFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::path::{Component, Path};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, UNIX_EPOCH};

use fuser::{INodeNo, Notifier};
use rustix::fs::{Mode, OFlags, ResolveFlags};
use tlfs_engine::{EditError, Engine, GroupApplied, Observed, Origin, Target, Writer, text::Rejection};
use tlfs_proto::{
    BlameLine, CONTROL_DIR, Change, ConflictInfo, DiffHunk, Edited, FileEdit, Pin, Request, Response, RestoreTarget,
    SnapshotInfo, Take, VersionEntry, WriterInfo,
};

use crate::fs::SaveHook;
use crate::identity;
use crate::nodes::{self, Nodes};
use crate::persist::Store;

#[derive(Clone, Copy)]
struct Caller {
    uid: u32,
    gid: u32,
    pid: u32,
}

struct Subscriber {
    caller: Caller,
    stream: UnixStream,
}

pub struct Control {
    engine: Mutex<Engine>,
    nodes: Arc<Mutex<Nodes>>,
    notifier: Notifier,
    subscribers: Mutex<Vec<Subscriber>>,
    store: Store,
    memory_limit: usize,
}

pub struct Persistence {
    pub store: Store,
    pub writeback: Duration,
    pub memory_limit: usize,
    pub min_free_percent: u64,
}

struct Failure {
    kind: &'static str,
    message: String,
}

fn failure(kind: &'static str, message: impl std::fmt::Display) -> Failure {
    Failure { kind, message: message.to_string() }
}

fn edit_failure(err: EditError) -> Failure {
    let kind = match &err {
        EditError::NotManaged => "not_managed",
        EditError::UnknownVersion(_) => "unknown_version",
        EditError::UnknownConflict(_) => "unknown_conflict",
        EditError::Pruned(_) => "pruned",
        EditError::NeedsConfirmation(_) => "needs_confirmation",
        EditError::UnknownGroup(_) => "unknown_group",
        EditError::DuplicateFile(_) => "bad_edit",
        EditError::UnknownSnapshot(_) => "unknown_snapshot",
        EditError::SnapshotExists(_) => "snapshot_exists",
        EditError::BadSnapshotName => "bad_name",
        EditError::NoVersionAt => "no_version",
        EditError::Overlap { .. } | EditError::OutOfRange { .. } => "bad_edit",
        EditError::Rejected(Rejection::NotUtf8 | Rejection::HasNul) => "not_text",
        EditError::Rejected(_) => "too_large",
    };
    failure(kind, err)
}

fn in_file(path: &str, err: EditError) -> Failure {
    let failure = edit_failure(err);
    if path.is_empty() { failure } else { Failure { message: format!("{path}: {}", failure.message), ..failure } }
}

fn checked_path(path: &str) -> Result<&str, Failure> {
    let mut components = Path::new(path).components();
    let first = components.next();
    let valid = matches!(first, Some(Component::Normal(name)) if name != CONTROL_DIR)
        && components.all(|c| matches!(c, Component::Normal(_)));
    if valid { Ok(path) } else { Err(failure("bad_path", format!("{path:?} is not a path inside the mount"))) }
}

fn permitted(stat: &rustix::fs::Stat, caller: &Caller, write: bool) -> bool {
    if caller.uid == 0 {
        return true;
    }
    let bits = if caller.uid == stat.st_uid {
        stat.st_mode >> 6
    } else if caller.gid == stat.st_gid {
        stat.st_mode >> 3
    } else {
        stat.st_mode
    };
    bits & if write { 0o2 } else { 0o4 } != 0
}

fn writer_of(caller: &Caller, requested_agent: Option<String>) -> Writer {
    identity::writer(caller.uid, caller.pid, requested_agent)
}

fn writer_info(w: &Writer) -> WriterInfo {
    WriterInfo { uid: w.uid, pid: w.pid, program: w.program.clone(), agent: w.agent.clone() }
}

fn lines(lines: &[Vec<u8>]) -> Vec<String> {
    lines.iter().map(|l| String::from_utf8_lossy(l).into_owned()).collect()
}

fn conflict_info(path: &str, c: &tlfs_engine::Conflict) -> ConflictInfo {
    ConflictInfo {
        id: c.id,
        path: path.to_owned(),
        base: c.base,
        against: c.against,
        start: c.start,
        delete: c.delete,
        ours: lines(&c.ours),
        theirs: lines(&c.theirs),
        writer: c.writer.as_ref().map(writer_info),
        resolved: c.resolved,
    }
}

fn version_entry(info: &tlfs_engine::VersionInfo, pruned: bool) -> VersionEntry {
    VersionEntry {
        number: info.number,
        unix_time: info.time.duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0),
        origin: match info.origin {
            Origin::Activation => "activation",
            Origin::Edit => "edit",
            Origin::External => "external",
            Origin::Resolution => "resolution",
            Origin::Restore => "restore",
        }
        .into(),
        writer: info.writer.as_ref().map(writer_info),
        group: info.group,
        pruned,
    }
}

impl Control {
    pub fn start(
        socket: &Path,
        nodes: Arc<Mutex<Nodes>>,
        notifier: Notifier,
        persistence: Persistence,
    ) -> std::io::Result<Arc<Control>> {
        let engine = persistence.store.load()?;
        if let Some(dir) = socket.parent() {
            std::fs::create_dir_all(dir)?;
        }
        let _ = std::fs::remove_file(socket);
        let listener = tlfs_proto::listen(socket)?;
        rustix::fs::chmod(socket, Mode::from_raw_mode(0o666))?;
        let control = Arc::new(Control {
            engine: Mutex::new(engine),
            nodes,
            notifier,
            subscribers: Mutex::new(Vec::new()),
            store: persistence.store,
            memory_limit: persistence.memory_limit,
        });
        let serving = Arc::clone(&control);
        std::thread::spawn(move || {
            for stream in listener.incoming().flatten() {
                let control = Arc::clone(&serving);
                std::thread::spawn(move || control.serve(stream));
            }
        });
        let flushing = Arc::clone(&control);
        std::thread::spawn(move || {
            loop {
                std::thread::sleep(persistence.writeback);
                flushing.relieve_space(persistence.min_free_percent);
                if let Err(err) = flushing.flush() {
                    eprintln!("tlfsd: writing the version store failed: {err}");
                }
            }
        });
        Ok(control)
    }

    pub fn flush(&self) -> std::io::Result<()> {
        let mut engine = self.engine();
        self.store.write(engine.pending())
    }

    fn flush_if_over_limit(&self, engine: &mut Engine) {
        if engine.unflushed_bytes() > self.memory_limit
            && let Err(err) = self.store.write(engine.pending())
        {
            eprintln!("tlfsd: writing the version store failed: {err}");
        }
    }

    fn serve(&self, stream: UnixStream) {
        let Ok(cred) = rustix::net::sockopt::socket_peercred(&stream) else { return };
        let caller =
            Caller { uid: cred.uid.as_raw(), gid: cred.gid.as_raw(), pid: cred.pid.as_raw_nonzero().get() as u32 };
        let Ok(mut writer) = stream.try_clone() else { return };
        let mut reader = BufReader::new(stream);
        while let Ok(Some(request)) = tlfs_proto::receive::<Request>(&mut reader) {
            let response = match request {
                Request::Watch => match writer.try_clone() {
                    Ok(stream) => {
                        self.subscribers.lock().unwrap_or_else(|p| p.into_inner()).push(Subscriber { caller, stream });
                        Response::Watching
                    }
                    Err(err) => Response::Error { kind: "io".into(), message: err.to_string() },
                },
                request => self.handle(&caller, request),
            };
            if tlfs_proto::send(&mut writer, &response).is_err() {
                return;
            }
        }
    }

    fn engine(&self) -> std::sync::MutexGuard<'_, Engine> {
        self.engine.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    fn open_beneath(&self, path: &str, write: bool) -> Result<OwnedFd, Failure> {
        let root =
            self.nodes.lock().unwrap_or_else(|p| p.into_inner()).fd(nodes::ROOT).map_err(|e| failure("io", e))?;
        let flags = if write { OFlags::RDWR } else { OFlags::RDONLY };
        rustix::fs::openat2(
            root.as_fd(),
            path,
            flags | OFlags::CLOEXEC | OFlags::NOFOLLOW,
            Mode::empty(),
            ResolveFlags::BENEATH | ResolveFlags::NO_SYMLINKS,
        )
        .map_err(|e| {
            let kind = if matches!(e, rustix::io::Errno::ACCESS | rustix::io::Errno::PERM) {
                "permission"
            } else {
                "not_found"
            };
            failure(kind, format!("{path}: {e}"))
        })
    }

    fn open(&self, path: &str, caller: &Caller, write: bool) -> Result<OwnedFd, Failure> {
        let fd = self.open_beneath(path, write)?;
        let stat = rustix::fs::fstat(&fd).map_err(|e| failure("io", e))?;
        if rustix::fs::FileType::from_raw_mode(stat.st_mode) != rustix::fs::FileType::RegularFile {
            return Err(failure("not_text", format!("{path} is not a regular file")));
        }
        if !permitted(&stat, caller, write) {
            return Err(failure("permission", format!("{path}: permission denied")));
        }
        Ok(fd)
    }

    fn handle(&self, caller: &Caller, request: Request) -> Response {
        let result = match request {
            Request::Status { path } => self.status(caller, &path),
            Request::Log { path } => self.log(caller, &path),
            Request::Show { path, version } => self.show(caller, &path, version),
            Request::Edit { agent, files } => self.edit(caller, agent, files),
            Request::Conflicts { path } => self.conflicts(caller, &path),
            Request::Resolve { path, id, take } => self.resolve(caller, &path, id, take),
            Request::Watch => Ok(Response::Watching),
            Request::Diff { path, from, to } => self.diff(caller, &path, from, to),
            Request::Blame { path, version } => self.blame(caller, &path, version),
            Request::Restore { path, to } => self.restore(caller, &path, to),
            Request::Snapshot { name } => self.snapshot(&name),
            Request::Snapshots => Ok(self.list_snapshots(caller)),
            Request::DropSnapshot { name } => self.drop_snapshot(&name),
            Request::UndoGroup { group } => self.undo_group(caller, group),
            Request::Manage { path } => self.manage(caller, &path),
            Request::Release { path, confirm } => self.release(caller, &path, confirm),
        };
        result.unwrap_or_else(|f| Response::Error { kind: f.kind.into(), message: f.message })
    }

    fn status(&self, caller: &Caller, path: &str) -> Result<Response, Failure> {
        self.open(checked_path(path)?, caller, false)?;
        let version = self.engine().file(path).map(|file| file.current_number());
        Ok(Response::Status { managed: version.is_some(), version })
    }

    fn log(&self, caller: &Caller, path: &str) -> Result<Response, Failure> {
        self.open(checked_path(path)?, caller, false)?;
        let engine = self.engine();
        let file = engine.file(path).ok_or_else(|| edit_failure(EditError::NotManaged))?;
        Ok(Response::Log {
            versions: file.history().map(|info| version_entry(info, file.is_pruned(info.number))).collect(),
        })
    }

    fn show(&self, caller: &Caller, path: &str, version: Option<u64>) -> Result<Response, Failure> {
        let fd = self.open(checked_path(path)?, caller, false)?;
        let content = match self.engine().file(path) {
            Some(file) => file.content(version).map_err(edit_failure)?,
            None if version.is_none() => read_all(&fd).map_err(|e| failure("io", e))?,
            None => return Err(edit_failure(EditError::NotManaged)),
        };
        Ok(Response::Show { content: String::from_utf8_lossy(&content).into_owned() })
    }

    fn open_all(&self, paths: &[&str], caller: &Caller) -> Result<HashMap<String, OwnedFd>, Failure> {
        let mut fds = HashMap::new();
        for path in paths {
            fds.insert((*path).to_owned(), self.open(checked_path(path)?, caller, true)?);
        }
        Ok(fds)
    }

    fn finish(
        &self,
        mut engine: MutexGuard<'_, Engine>,
        fds: &HashMap<String, OwnedFd>,
        result: GroupApplied,
    ) -> Result<Response, Failure> {
        for (path, applied) in &result.files {
            self.write_back(&fds[path], applied)?;
        }
        self.flush_if_over_limit(&mut engine);
        drop(engine);
        let mut files = Vec::with_capacity(result.files.len());
        for (path, applied) in &result.files {
            if applied.created {
                self.invalidate(&fds[path]);
            }
            self.announce(path, applied);
            files.push(Edited {
                path: path.clone(),
                version: applied.version,
                created: applied.created,
                group: result.group,
                conflicts: applied.conflicts.iter().map(|c| conflict_info(path, c)).collect(),
                same_gap_inserts: applied.same_gap_inserts,
            });
        }
        Ok(Response::Edited { files })
    }

    fn edit(&self, caller: &Caller, agent: Option<String>, files: Vec<FileEdit>) -> Result<Response, Failure> {
        if files.is_empty() {
            return Err(failure("bad_edit", "an edit request names at least one file"));
        }
        let paths: Vec<&str> = files.iter().map(|f| f.path.as_str()).collect();
        let fds = self.open_all(&paths, caller)?;
        let mut engine = self.engine();
        let mut edits = Vec::with_capacity(files.len());
        for file in files {
            let on_disk = read_all(&fds[&file.path]).map_err(|e| failure("io", e))?;
            let replaces = file
                .replaces
                .into_iter()
                .map(|r| tlfs_engine::Replace {
                    start: r.start,
                    delete: r.delete,
                    lines: r.lines.into_iter().map(String::into_bytes).collect(),
                })
                .collect();
            edits.push(tlfs_engine::FileEdit { path: file.path, on_disk, base: file.base, replaces });
        }
        let writer = writer_of(caller, agent);
        let result = engine.edit_many(edits, Some(writer)).map_err(|(path, err)| in_file(&path, err))?;
        self.finish(engine, &fds, result)
    }

    fn undo_group(&self, caller: &Caller, group: u64) -> Result<Response, Failure> {
        let members = self.engine().group_members(group);
        if members.is_empty() {
            return Err(edit_failure(EditError::UnknownGroup(group)));
        }
        let paths: Vec<&str> = members.iter().map(String::as_str).collect();
        let fds = self.open_all(&paths, caller)?;
        let mut engine = self.engine();
        let mut on_disk = HashMap::new();
        for (path, fd) in &fds {
            on_disk.insert(path.clone(), read_all(fd).map_err(|e| failure("io", e))?);
        }
        let writer = writer_of(caller, None);
        let result = engine
            .undo_group(group, |path| on_disk.remove(path).unwrap_or_default(), Some(writer))
            .map_err(|(path, err)| in_file(&path, err))?;
        self.finish(engine, &fds, result)
    }

    fn announce(&self, path: &str, applied: &tlfs_engine::Applied) {
        let events: Vec<Response> = applied
            .conflicts
            .iter()
            .map(|c| (Change::Added, c))
            .chain(applied.resolved.iter().map(|c| (Change::Resolved, c)))
            .map(|(change, c)| Response::Event { change, conflict: conflict_info(path, c) })
            .collect();
        if events.is_empty() {
            return;
        }
        let mut subscribers = self.subscribers.lock().unwrap_or_else(|p| p.into_inner());
        subscribers.retain_mut(|subscriber| {
            if self.open(path, &subscriber.caller, false).is_err() {
                return true;
            }
            events.iter().all(|event| tlfs_proto::send(&mut subscriber.stream, event).is_ok())
        });
    }

    fn write_back(&self, fd: &OwnedFd, applied: &tlfs_engine::Applied) -> Result<(), Failure> {
        if applied.created {
            write_all(fd, &applied.content).map_err(|e| failure("io", e))?;
        }
        Ok(())
    }

    fn conflicts(&self, caller: &Caller, path: &str) -> Result<Response, Failure> {
        self.open(checked_path(path)?, caller, false)?;
        let engine = self.engine();
        let file = engine.file(path).ok_or_else(|| edit_failure(EditError::NotManaged))?;
        Ok(Response::Conflicts { conflicts: file.conflicts().map(|c| conflict_info(path, c)).collect() })
    }

    fn resolve(&self, caller: &Caller, path: &str, id: u64, take: Take) -> Result<Response, Failure> {
        let fd = self.open(checked_path(path)?, caller, true)?;
        let mut engine = self.engine();
        let on_disk = read_all(&fd).map_err(|e| failure("io", e))?;
        let take = match take {
            Take::Ours => tlfs_engine::Take::Ours,
            Take::Theirs => tlfs_engine::Take::Theirs,
        };
        let applied = engine.resolve(path, &on_disk, id, take, Some(writer_of(caller, None))).map_err(edit_failure)?;
        self.write_back(&fd, &applied)?;
        self.flush_if_over_limit(&mut engine);
        drop(engine);
        if applied.created {
            self.invalidate(&fd);
        }
        self.announce(path, &applied);
        let edited = Edited {
            path: path.to_owned(),
            version: applied.version,
            created: applied.created,
            group: None,
            conflicts: Vec::new(),
            same_gap_inserts: 0,
        };
        Ok(Response::Edited { files: vec![edited] })
    }

    fn invalidate(&self, fd: &OwnedFd) {
        let Ok(stat) = rustix::fs::fstat(fd) else { return };
        let ino = self.nodes.lock().unwrap_or_else(|p| p.into_inner()).ino_of(&stat);
        if let Some(ino) = ino {
            let _ = self.notifier.inval_inode(INodeNo(ino), 0, 0);
        }
    }
}

fn read_all(fd: &OwnedFd) -> std::io::Result<Vec<u8>> {
    let mut file = std::fs::File::from(fd.try_clone()?);
    let mut out = Vec::new();
    std::io::Seek::rewind(&mut file)?;
    file.read_to_end(&mut out)?;
    Ok(out)
}

fn write_all(fd: &OwnedFd, content: &[u8]) -> std::io::Result<()> {
    let mut written = 0;
    while written < content.len() {
        written += rustix::io::pwrite(fd, &content[written..], written as u64)?;
    }
    rustix::fs::ftruncate(fd, content.len() as u64)?;
    Ok(())
}

fn texts(lines: &[Vec<u8>]) -> Vec<String> {
    lines.iter().map(|l| String::from_utf8_lossy(l).into_owned()).collect()
}

fn engine_target(to: RestoreTarget) -> Target {
    match to {
        RestoreTarget::Version(number) => Target::Version(number),
        RestoreTarget::Time(secs) => Target::Time(UNIX_EPOCH + Duration::from_secs(secs)),
        RestoreTarget::Snapshot(name) => Target::Snapshot(name),
    }
}

impl Control {
    fn diff(&self, caller: &Caller, path: &str, from: u64, to: Option<u64>) -> Result<Response, Failure> {
        self.open(checked_path(path)?, caller, false)?;
        let engine = self.engine();
        let file = engine.file(path).ok_or_else(|| edit_failure(EditError::NotManaged))?;
        let hunks = file.diff(from, to).map_err(edit_failure)?;
        let hunks = hunks
            .into_iter()
            .map(|h| DiffHunk {
                old_start: h.old_start,
                old: texts(&h.old),
                new_start: h.new_start,
                new: texts(&h.new),
            })
            .collect();
        Ok(Response::Diff { hunks })
    }

    fn blame(&self, caller: &Caller, path: &str, version: Option<u64>) -> Result<Response, Failure> {
        self.open(checked_path(path)?, caller, false)?;
        let engine = self.engine();
        let file = engine.file(path).ok_or_else(|| edit_failure(EditError::NotManaged))?;
        let lines = file
            .blame(version)
            .map_err(edit_failure)?
            .into_iter()
            .map(|l| BlameLine {
                version: l.version,
                writer: l.writer.as_ref().map(writer_info),
                text: String::from_utf8_lossy(&l.text).into_owned(),
            })
            .collect();
        Ok(Response::Blame { lines })
    }

    fn restore(&self, caller: &Caller, path: &str, to: RestoreTarget) -> Result<Response, Failure> {
        let target = engine_target(to);
        if !path.is_empty() {
            checked_path(path)?;
        }
        let mut engine = self.engine();
        let is_dir = path.is_empty() || engine.file(path).is_none();
        if is_dir && matches!(target, Target::Version(_)) {
            return Err(failure("bad_target", "a directory is restored to a snapshot or a time, not a version"));
        }
        let mut paths: Vec<String> =
            if is_dir { engine.managed_under(path).map(str::to_owned).collect() } else { vec![path.to_owned()] };
        paths.sort();
        let writer = writer_of(caller, None);
        let mut written = Vec::new();
        let mut files = Vec::new();
        for path in paths {
            let fd = match self.open(&path, caller, true) {
                Ok(fd) => fd,
                Err(_) if is_dir => continue,
                Err(err) => return Err(err),
            };
            let on_disk = read_all(&fd).map_err(|e| failure("io", e))?;
            let applied = match engine.restore(&path, &on_disk, &target, Some(writer.clone())) {
                Ok(applied) => applied,
                Err(EditError::NoVersionAt) if is_dir => continue,
                Err(err) => return Err(edit_failure(err)),
            };
            self.write_back(&fd, &applied)?;
            files.push(Edited {
                path: path.clone(),
                version: applied.version,
                created: applied.created,
                group: None,
                conflicts: Vec::new(),
                same_gap_inserts: 0,
            });
            if applied.created {
                written.push(fd);
            }
        }
        self.flush_if_over_limit(&mut engine);
        drop(engine);
        for fd in &written {
            self.invalidate(fd);
        }
        Ok(Response::Restored { files })
    }

    fn snapshot(&self, name: &str) -> Result<Response, Failure> {
        self.engine().take_snapshot(name).map_err(edit_failure)?;
        self.flush().map_err(|e| failure("io", e))?;
        Ok(Response::Done)
    }

    fn drop_snapshot(&self, name: &str) -> Result<Response, Failure> {
        self.engine().drop_snapshot(name).map_err(edit_failure)?;
        self.flush().map_err(|e| failure("io", e))?;
        Ok(Response::Done)
    }

    fn list_snapshots(&self, caller: &Caller) -> Response {
        let engine = self.engine();
        let snapshots = engine
            .snapshots()
            .map(|(name, snapshot)| SnapshotInfo {
                name: name.to_owned(),
                unix_time: snapshot.time.duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0),
                pins: snapshot
                    .pins
                    .iter()
                    .filter(|(path, _)| self.open(path, caller, false).is_ok())
                    .map(|(path, version)| Pin { path: path.clone(), version: *version })
                    .collect(),
            })
            .collect();
        Response::Snapshots { snapshots }
    }
}

impl SaveHook for Control {
    fn saved(&self, path: &str, writer: Writer) {
        let mut engine = self.engine();
        if engine.file(path).is_none() {
            return;
        }
        let Ok(fd) = self.open_beneath(path, false) else { return };
        let Ok(on_disk) = read_all(&fd) else { return };
        match engine.observe(path, &on_disk, Some(writer)) {
            Observed::Recorded(_) => self.flush_if_over_limit(&mut engine),
            Observed::Released(reason) => eprintln!("tlfsd: {path} leaves line management: {reason}"),
            Observed::NotManaged | Observed::Unchanged => {}
        }
    }

    fn sync(&self) -> std::io::Result<()> {
        self.flush()
    }
}

impl Control {
    fn manage(&self, caller: &Caller, path: &str) -> Result<Response, Failure> {
        let fd = self.open(checked_path(path)?, caller, true)?;
        let mut engine = self.engine();
        let on_disk = read_all(&fd).map_err(|e| failure("io", e))?;
        let version = engine.manage(path, &on_disk, Some(writer_of(caller, None))).map_err(|e| in_file(path, e))?;
        Ok(Response::Status { managed: true, version: Some(version) })
    }

    fn release(&self, caller: &Caller, path: &str, confirm: bool) -> Result<Response, Failure> {
        self.open(checked_path(path)?, caller, true)?;
        self.engine().release(path, confirm).map_err(|e| in_file(path, e))?;
        self.flush().map_err(|e| failure("io", e))?;
        Ok(Response::Status { managed: false, version: None })
    }

    fn relieve_space(&self, min_free_percent: u64) {
        let root = self.nodes.lock().unwrap_or_else(|p| p.into_inner()).fd(nodes::ROOT);
        let Ok(stats) = root.and_then(|fd| rustix::fs::fstatvfs(fd.as_fd())) else { return };
        let wanted = stats.f_blocks.saturating_mul(min_free_percent) / 100;
        if stats.f_bavail >= wanted {
            return;
        }
        let short = (wanted - stats.f_bavail).saturating_mul(stats.f_frsize) / tlfs_engine::text::BLOCK_SIZE as u64;
        let pruned = self.engine().prune_for_space(short as usize);
        if pruned > 0 {
            eprintln!("tlfsd: free space below {min_free_percent}%, cleared {pruned} old version(s)");
        }
    }
}
