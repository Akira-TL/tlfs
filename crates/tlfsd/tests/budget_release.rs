use std::fs;
use std::thread::sleep;
use std::time::Duration;

use tlfs_proto::{FileEdit, Replace, Request, Response, VersionEntry};

mod common;

use common::Mount;

fn status(mount: &Mount, path: &str) -> Response {
    mount.call(&Request::Status { path: path.into() })
}

fn log(mount: &Mount, path: &str) -> Vec<VersionEntry> {
    match mount.call(&Request::Log { path: path.into() }) {
        Response::Log { versions } => versions,
        _ => Vec::new(),
    }
}

fn replace_first(mount: &Mount, path: &str, line: &str) {
    let replaces = vec![Replace { start: 1, delete: 1, lines: vec![line.into()] }];
    let request = Request::Edit { agent: None, files: vec![FileEdit { path: path.into(), base: None, replaces }] };
    let response = mount.call(&request);
    assert!(matches!(response, Response::Edited { .. }), "{response:?}");
}

fn wait_until(mut ready: impl FnMut() -> bool) {
    for _ in 0..200 {
        if ready() {
            return;
        }
        sleep(Duration::from_millis(25));
    }
    panic!("condition not reached");
}

#[test]
fn manage_starts_line_management_without_an_edit() {
    let mount = Mount::start("budget-manage");
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    assert_eq!(
        mount.call(&Request::Manage { path: "f.txt".into() }),
        Response::Status { managed: true, version: Some(0) }
    );
    fs::write(mount.point.join("f.txt"), "b\n").unwrap();
    wait_until(|| log(&mount, "f.txt").len() == 2);
    let binary = mount.call(&Request::Manage { path: "missing.txt".into() });
    assert!(matches!(binary, Response::Error { kind, .. } if kind == "not_found"));
}

#[test]
fn release_asks_for_confirmation_when_something_depends_on_the_history() {
    let mut mount = Mount::start("budget-release");
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    replace_first(&mount, "f.txt", "b");
    mount.call(&Request::Snapshot { name: "s".into() });
    let refused = mount.call(&Request::Release { path: "f.txt".into(), confirm: false });
    assert!(
        matches!(&refused, Response::Error { kind, message } if kind == "needs_confirmation" && message.contains("s"))
    );
    let released = mount.call(&Request::Release { path: "f.txt".into(), confirm: true });
    assert_eq!(released, Response::Status { managed: false, version: None });
    fs::write(mount.point.join("f.txt"), "c\n").unwrap();
    sleep(Duration::from_millis(200));
    assert_eq!(status(&mount, "f.txt"), Response::Status { managed: false, version: None });
    mount.unmount();
    mount.restart(&[]);
    assert_eq!(status(&mount, "f.txt"), Response::Status { managed: false, version: None });
    let Response::Snapshots { snapshots } = mount.call(&Request::Snapshots) else { panic!() };
    assert!(snapshots[0].pins.is_empty());
    assert_eq!(fs::read_to_string(mount.point.join("f.txt")).unwrap(), "c\n");
}

#[test]
fn history_stays_within_the_budget_on_disk_and_across_restarts() {
    let mut mount = Mount::start("budget-trim");
    let start: String = (0..200).map(|n| format!("line {n}\n")).collect();
    fs::write(mount.point.join("f.txt"), start).unwrap();
    for n in 0..150 {
        replace_first(&mount, "f.txt", &format!("{n} {}", "z".repeat(2000)));
    }
    let versions = log(&mount, "f.txt");
    assert!(versions[0].pruned && !versions.last().unwrap().pruned);
    assert!(matches!(
        mount.call(&Request::Show { path: "f.txt".into(), version: Some(0) }),
        Response::Error { kind, .. } if kind == "pruned"
    ));
    mount.unmount();
    let lines = fs::metadata(mount.backing.join(".tlfs/store/1.lines")).unwrap().len();
    assert!(lines <= 64 * 4096, "{lines}");
    mount.restart(&[]);
    let reloaded = log(&mount, "f.txt");
    let flags = |v: &[VersionEntry]| v.iter().map(|e| e.pruned).collect::<Vec<_>>();
    assert_eq!(flags(&reloaded), flags(&versions));
}

#[test]
fn low_disk_space_clears_old_versions_across_files() {
    let mount = Mount::start_with("budget-space", &["--writeback", "1", "--min-free-percent", "100"]);
    for path in ["a.txt", "b.txt"] {
        fs::write(mount.point.join(path), "x\n").unwrap();
        replace_first(&mount, path, "y");
        replace_first(&mount, path, "z");
    }
    wait_until(|| ["a.txt", "b.txt"].iter().all(|p| log(&mount, p).iter().filter(|v| v.pruned).count() == 2));
    assert_eq!(fs::read_to_string(mount.point.join("a.txt")).unwrap(), "z\n");
}
