use std::fs::File;
use std::io::{self, BufRead, Write};
use std::os::fd::AsRawFd;
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

pub const CONTROL_DIR: &str = ".tlfs";
pub const SOCKET_NAME: &str = "control.sock";
pub const FSNAME_PREFIX: &str = "tlfs@";
pub const AGENT_ENV: &str = "TLFS_AGENT";

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct Replace {
    pub start: usize,
    pub delete: usize,
    pub lines: Vec<String>,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct FileEdit {
    pub path: String,
    pub base: Option<u64>,
    pub replaces: Vec<Replace>,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
#[serde(tag = "op", rename_all = "snake_case")]
pub enum Request {
    Status { path: String },
    Log { path: String },
    Show { path: String, version: Option<u64> },
    Edit { agent: Option<String>, files: Vec<FileEdit> },
    Conflicts { path: String },
    Resolve { path: String, id: u64, take: Take },
    Watch,
    Diff { path: String, from: u64, to: Option<u64> },
    Blame { path: String, version: Option<u64> },
    Restore { path: String, to: RestoreTarget },
    Snapshot { name: String },
    Snapshots,
    DropSnapshot { name: String },
    UndoGroup { group: u64 },
    Manage { path: String },
    Release { path: String, confirm: bool },
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum RestoreTarget {
    Version(u64),
    Time(u64),
    Snapshot(String),
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct DiffHunk {
    pub old_start: usize,
    pub old: Vec<String>,
    pub new_start: usize,
    pub new: Vec<String>,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct BlameLine {
    pub version: u64,
    pub writer: Option<WriterInfo>,
    pub text: String,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct Pin {
    pub path: String,
    pub version: u64,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct SnapshotInfo {
    pub name: String,
    pub unix_time: u64,
    pub pins: Vec<Pin>,
}

#[derive(Serialize, Deserialize, Debug, Clone, Copy, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum Change {
    Added,
    Resolved,
}

#[derive(Serialize, Deserialize, Debug, Clone, Copy, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum Take {
    Ours,
    Theirs,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct ConflictInfo {
    pub id: u64,
    pub path: String,
    pub base: u64,
    pub against: u64,
    pub start: usize,
    pub delete: usize,
    pub ours: Vec<String>,
    pub theirs: Vec<String>,
    pub writer: Option<WriterInfo>,
    pub resolved: bool,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct WriterInfo {
    pub uid: u32,
    pub pid: u32,
    pub program: String,
    pub agent: Option<String>,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct VersionEntry {
    pub number: u64,
    pub unix_time: u64,
    pub origin: String,
    pub writer: Option<WriterInfo>,
    pub group: Option<u64>,
    pub pruned: bool,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
pub struct Edited {
    pub path: String,
    pub version: u64,
    pub created: bool,
    pub group: Option<u64>,
    pub conflicts: Vec<ConflictInfo>,
    pub same_gap_inserts: usize,
}

#[derive(Serialize, Deserialize, Debug, Clone, PartialEq, Eq)]
#[serde(tag = "result", rename_all = "snake_case")]
pub enum Response {
    Status { managed: bool, version: Option<u64> },
    Log { versions: Vec<VersionEntry> },
    Show { content: String },
    Edited { files: Vec<Edited> },
    Conflicts { conflicts: Vec<ConflictInfo> },
    Watching,
    Event { change: Change, conflict: ConflictInfo },
    Diff { hunks: Vec<DiffHunk> },
    Blame { lines: Vec<BlameLine> },
    Restored { files: Vec<Edited> },
    Snapshots { snapshots: Vec<SnapshotInfo> },
    Done,
    Error { kind: String, message: String },
}

pub fn socket_in(backing: &Path) -> PathBuf {
    backing.join(CONTROL_DIR).join(SOCKET_NAME)
}

const SUN_PATH_MAX: usize = 107;

fn with_short_path<T>(socket: &Path, act: impl FnOnce(&Path) -> io::Result<T>) -> io::Result<T> {
    if socket.as_os_str().len() <= SUN_PATH_MAX {
        return act(socket);
    }
    let dir = File::open(socket.parent().ok_or_else(|| io::Error::other("socket path has no directory"))?)?;
    let name = socket.file_name().ok_or_else(|| io::Error::other("socket path has no file name"))?;
    act(&Path::new(&format!("/proc/self/fd/{}", dir.as_raw_fd())).join(name))
}

pub fn listen(socket: &Path) -> io::Result<UnixListener> {
    with_short_path(socket, |path| UnixListener::bind(path))
}

pub fn connect(socket: &Path) -> io::Result<UnixStream> {
    with_short_path(socket, |path| UnixStream::connect(path))
}

pub fn send<T: Serialize>(writer: &mut impl Write, message: &T) -> io::Result<()> {
    let mut line = serde_json::to_vec(message).map_err(io::Error::other)?;
    line.push(b'\n');
    writer.write_all(&line)?;
    writer.flush()
}

pub fn receive<T: for<'de> Deserialize<'de>>(reader: &mut impl BufRead) -> io::Result<Option<T>> {
    let mut line = String::new();
    if reader.read_line(&mut line)? == 0 {
        return Ok(None);
    }
    serde_json::from_str(&line).map(Some).map_err(|err| io::Error::new(io::ErrorKind::InvalidData, err))
}

pub struct MountInfo {
    pub mountpoint: PathBuf,
    pub socket: PathBuf,
}

fn unescape_mount_field(field: &str) -> String {
    let bytes = field.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'\\' && i + 3 < bytes.len() && bytes[i + 1..i + 4].iter().all(|b| (b'0'..=b'7').contains(b)) {
            out.push((bytes[i + 1] - b'0') * 64 + (bytes[i + 2] - b'0') * 8 + (bytes[i + 3] - b'0'));
            i += 4;
        } else {
            out.push(bytes[i]);
            i += 1;
        }
    }
    String::from_utf8_lossy(&out).into_owned()
}

pub fn find_mount(path: &Path, mounts: &str) -> Option<MountInfo> {
    mounts
        .lines()
        .filter_map(|line| {
            let mut fields = line.split(' ');
            let source = unescape_mount_field(fields.next()?);
            let mountpoint = PathBuf::from(unescape_mount_field(fields.next()?));
            let socket = source.strip_prefix(FSNAME_PREFIX)?;
            path.starts_with(&mountpoint).then(|| MountInfo { mountpoint, socket: PathBuf::from(socket) })
        })
        .max_by_key(|info| info.mountpoint.as_os_str().len())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_the_innermost_tlfs_mount() {
        let mounts = "tlfs@/b/.tlfs/control.sock /m fuse rw 0 0\n\
                      /dev/sda / ext4 rw 0 0\n\
                      tlfs@/c\\040d/.tlfs/control.sock /m/inner\\040dir fuse.tlfs rw 0 0\n";
        let info = find_mount(Path::new("/m/inner dir/x.txt"), mounts).unwrap();
        assert_eq!(info.mountpoint, PathBuf::from("/m/inner dir"));
        assert_eq!(info.socket, PathBuf::from("/c d/.tlfs/control.sock"));
        assert!(find_mount(Path::new("/elsewhere"), mounts).is_none());
    }

    #[test]
    fn requests_round_trip_as_json_lines() {
        let request = Request::Edit {
            agent: Some("a1".into()),
            files: vec![FileEdit {
                path: "f.txt".into(),
                base: Some(3),
                replaces: vec![Replace { start: 2, delete: 1, lines: vec!["x".into()] }],
            }],
        };
        let mut buf = Vec::new();
        send(&mut buf, &request).unwrap();
        let back: Request = receive(&mut buf.as_slice()).unwrap().unwrap();
        assert_eq!(back, request);
    }
}
