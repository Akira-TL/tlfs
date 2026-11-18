use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::time::{SystemTime, UNIX_EPOCH};

use tlfs_proto::{FileEdit, Replace, Request, Response, RestoreTarget};

mod common;

use common::Mount;

fn edit(mount: &Mount, path: &str, start: usize, delete: usize, lines: &[&str]) {
    let replaces = vec![Replace { start, delete, lines: lines.iter().map(|s| s.to_string()).collect() }];
    let request =
        Request::Edit { agent: Some("a".into()), files: vec![FileEdit { path: path.into(), base: None, replaces }] };
    let response = mount.call(&request);
    assert!(matches!(response, Response::Edited { .. }), "{response:?}");
}

fn read(mount: &Mount, path: &str) -> String {
    fs::read_to_string(mount.point.join(path)).unwrap()
}

fn restore(mount: &Mount, path: &str, to: RestoreTarget) -> Response {
    mount.call(&Request::Restore { path: path.into(), to })
}

#[test]
fn diff_and_blame_describe_the_history() {
    let mount = Mount::start("history-diff-blame");
    fs::write(mount.point.join("f.txt"), "a\nb\nc\n").unwrap();
    edit(&mount, "f.txt", 2, 1, &["B"]);
    edit(&mount, "f.txt", 4, 0, &["d"]);
    let Response::Diff { hunks } = mount.call(&Request::Diff { path: "f.txt".into(), from: 0, to: None }) else {
        panic!()
    };
    let shape: Vec<_> = hunks.iter().map(|h| (h.old_start, h.old.clone(), h.new_start, h.new.clone())).collect();
    assert_eq!(shape, vec![(2, vec!["b".into()], 2, vec!["B".into()]), (4, vec![], 4, vec!["d".into()])]);
    let Response::Blame { lines } = mount.call(&Request::Blame { path: "f.txt".into(), version: None }) else {
        panic!()
    };
    let versions: Vec<u64> = lines.iter().map(|l| l.version).collect();
    assert_eq!(versions, [0, 1, 0, 2]);
    assert_eq!(lines[1].writer.as_ref().and_then(|w| w.agent.as_deref()), Some("a"));
}

#[test]
fn a_file_goes_back_to_a_version_or_a_time() {
    let mount = Mount::start("history-restore-file");
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    edit(&mount, "f.txt", 1, 1, &["one"]);
    std::thread::sleep(std::time::Duration::from_millis(1100));
    let secs = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_secs();
    edit(&mount, "f.txt", 1, 1, &["two"]);
    assert!(matches!(restore(&mount, "f.txt", RestoreTarget::Version(0)), Response::Restored { .. }));
    assert_eq!(read(&mount, "f.txt"), "a\n");
    assert!(matches!(restore(&mount, "f.txt", RestoreTarget::Time(secs)), Response::Restored { .. }));
    assert_eq!(read(&mount, "f.txt"), "one\n");
    let Response::Log { versions } = mount.call(&Request::Log { path: "f.txt".into() }) else { panic!() };
    let origins: Vec<&str> = versions.iter().map(|v| v.origin.as_str()).collect();
    assert_eq!(origins, ["activation", "edit", "edit", "restore", "restore"]);
}

#[test]
fn a_snapshot_brings_back_a_directory_or_the_whole_mount() {
    let mut mount = Mount::start("history-snapshot");
    fs::create_dir(mount.point.join("sub")).unwrap();
    for path in ["sub/x.txt", "sub/y.txt", "top.txt"] {
        fs::write(mount.point.join(path), "start\n").unwrap();
        edit(&mount, path, 1, 1, &["kept"]);
    }
    assert_eq!(mount.call(&Request::Snapshot { name: "good".into() }), Response::Done);
    for path in ["sub/x.txt", "sub/y.txt", "top.txt"] {
        edit(&mount, path, 1, 1, &["later"]);
    }

    let Response::Restored { files } = restore(&mount, "sub", RestoreTarget::Snapshot("good".into())) else { panic!() };
    let paths: Vec<&str> = files.iter().map(|f| f.path.as_str()).collect();
    assert_eq!(paths, ["sub/x.txt", "sub/y.txt"]);
    assert_eq!((read(&mount, "sub/x.txt"), read(&mount, "top.txt")), ("kept\n".into(), "later\n".into()));
    let by_version = restore(&mount, "sub", RestoreTarget::Version(1));
    assert!(matches!(by_version, Response::Error { kind, .. } if kind == "bad_target"));

    mount.unmount();
    mount.restart(&[]);
    let Response::Snapshots { snapshots } = mount.call(&Request::Snapshots) else { panic!() };
    assert_eq!(snapshots.len(), 1);
    assert_eq!(snapshots[0].pins.len(), 3);
    restore(&mount, "", RestoreTarget::Snapshot("good".into()));
    assert_eq!(read(&mount, "top.txt"), "kept\n");
    assert_eq!(mount.call(&Request::DropSnapshot { name: "good".into() }), Response::Done);
    assert!(matches!(
        restore(&mount, "top.txt", RestoreTarget::Snapshot("good".into())),
        Response::Error { kind, .. } if kind == "unknown_snapshot"
    ));
}

#[test]
fn restoring_needs_write_permission() {
    let mount = Mount::start("history-permission");
    for path in ["locked.txt", "open.txt"] {
        fs::write(mount.point.join(path), "start\n").unwrap();
        edit(&mount, path, 1, 1, &["kept"]);
    }
    mount.call(&Request::Snapshot { name: "s".into() });
    for path in ["locked.txt", "open.txt"] {
        edit(&mount, path, 1, 1, &["later"]);
    }
    fs::set_permissions(mount.point.join("locked.txt"), fs::Permissions::from_mode(0o444)).unwrap();
    let single = restore(&mount, "locked.txt", RestoreTarget::Snapshot("s".into()));
    assert!(matches!(&single, Response::Error { kind, .. } if kind == "permission"), "{single:?}");
    let Response::Restored { files } = restore(&mount, "", RestoreTarget::Snapshot("s".into())) else { panic!() };
    assert_eq!(files.iter().map(|f| f.path.as_str()).collect::<Vec<_>>(), ["open.txt"]);
    assert_eq!((read(&mount, "locked.txt"), read(&mount, "open.txt")), ("later\n".into(), "kept\n".into()));
}
