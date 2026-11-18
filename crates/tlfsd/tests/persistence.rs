use std::fs::{self, OpenOptions};
use std::thread::sleep;
use std::time::Duration;

use tlfs_proto::{FileEdit, Replace, Request, Response, VersionEntry};

mod common;

use common::Mount;

const SLOW: &[&str] = &["--writeback", "3600"];

fn append(mount: &Mount, line: &str) {
    let lines = fs::read_to_string(mount.point.join("f.txt")).unwrap().lines().count();
    let replaces = vec![Replace { start: lines + 1, delete: 0, lines: vec![line.into()] }];
    let request = Request::Edit {
        agent: Some("tester".into()),
        files: vec![FileEdit { path: "f.txt".into(), base: None, replaces }],
    };
    assert!(matches!(mount.call(&request), Response::Edited { .. }));
}

fn log(mount: &Mount) -> Vec<VersionEntry> {
    match mount.call(&Request::Log { path: "f.txt".into() }) {
        Response::Log { versions } => versions,
        Response::Error { kind, .. } if kind == "not_managed" => Vec::new(),
        other => panic!("expected a log, got {other:?}"),
    }
}

fn origins(mount: &Mount) -> Vec<String> {
    log(mount).into_iter().map(|v| v.origin).collect()
}

#[test]
fn history_survives_an_orderly_restart() {
    let mut mount = Mount::start_with("persist-orderly", SLOW);
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    append(&mount, "b");
    append(&mount, "c");
    let before = log(&mount);
    mount.unmount();
    mount.restart(SLOW);
    assert_eq!(log(&mount), before);
    assert_eq!(fs::read_to_string(mount.point.join("f.txt")).unwrap(), "a\nb\nc\n");
    let first = mount.call(&Request::Show { path: "f.txt".into(), version: Some(0) });
    assert_eq!(first, Response::Show { content: "a\n".into() });
    append(&mount, "d");
    assert_eq!(origins(&mount), ["activation", "edit", "edit", "edit"]);
}

#[test]
fn fsync_writes_the_history_before_it_returns() {
    let mut mount = Mount::start_with("persist-fsync", SLOW);
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    append(&mount, "b");
    OpenOptions::new().write(true).open(mount.point.join("f.txt")).unwrap().sync_all().unwrap();
    mount.kill();
    mount.restart(SLOW);
    assert_eq!(origins(&mount), ["activation", "edit"]);
}

#[test]
fn a_crash_keeps_the_content_and_the_history_up_to_the_last_write() {
    let mut mount = Mount::start_with("persist-crash", SLOW);
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    append(&mount, "b");
    OpenOptions::new().write(true).open(mount.point.join("f.txt")).unwrap().sync_all().unwrap();
    append(&mount, "c");
    mount.kill();
    mount.restart(SLOW);
    assert_eq!(origins(&mount), ["activation", "edit"]);
    assert_eq!(fs::read_to_string(mount.point.join("f.txt")).unwrap(), "a\nb\nc\n");
    append(&mount, "d");
    assert_eq!(origins(&mount), ["activation", "edit", "external", "edit"]);
}

#[test]
fn the_writeback_interval_is_configurable() {
    let mut mount = Mount::start_with("persist-interval", &["--writeback", "1"]);
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    append(&mount, "b");
    sleep(Duration::from_millis(2500));
    mount.kill();
    mount.restart(SLOW);
    assert_eq!(origins(&mount), ["activation", "edit"]);
}

#[test]
fn going_over_the_memory_limit_writes_at_once() {
    let mut mount = Mount::start_with("persist-limit", &["--writeback", "3600", "--memory-limit", "1"]);
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    append(&mount, "b");
    mount.kill();
    mount.restart(SLOW);
    assert_eq!(origins(&mount), ["activation", "edit"]);
}
