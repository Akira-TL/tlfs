use std::fs;
use std::io::ErrorKind;

use tlfs_proto::{FileEdit, Replace, Request, Response};

mod common;

use common::Mount;

fn edit(path: &str, base: Option<u64>, replaces: Vec<Replace>) -> Request {
    Request::Edit { agent: Some("agent-a".into()), files: vec![FileEdit { path: path.into(), base, replaces }] }
}

fn replace(start: usize, delete: usize, lines: &[&str]) -> Replace {
    Replace { start, delete, lines: lines.iter().map(|s| s.to_string()).collect() }
}

fn error_kind(response: Response) -> String {
    match response {
        Response::Error { kind, .. } => kind,
        other => panic!("expected an error, got {other:?}"),
    }
}

#[test]
fn an_edit_puts_a_file_under_line_management() {
    let mount = Mount::start("line-edits-activate");
    let file = mount.point.join("a.txt");
    fs::write(&file, "one\ntwo\nthree\n").unwrap();
    assert_eq!(fs::read_to_string(&file).unwrap(), "one\ntwo\nthree\n");
    assert_eq!(
        mount.call(&Request::Status { path: "a.txt".into() }),
        Response::Status { managed: false, version: None }
    );

    let edits = vec![replace(1, 0, &["zero"]), replace(2, 1, &["TWO"]), replace(3, 1, &[]), replace(4, 0, &["four"])];
    let response = mount.call(&edit("a.txt", None, edits));
    assert!(matches!(&response, Response::Edited { files } if files[0].version == 1), "{response:?}");
    assert_eq!(fs::read_to_string(&file).unwrap(), "zero\none\nTWO\nfour\n");
    assert_eq!(fs::read_to_string(mount.backing.join("a.txt")).unwrap(), "zero\none\nTWO\nfour\n");

    let Response::Log { versions } = mount.call(&Request::Log { path: "a.txt".into() }) else { panic!() };
    let origins: Vec<&str> = versions.iter().map(|v| v.origin.as_str()).collect();
    assert_eq!(origins, ["activation", "edit"]);
    let writer = versions[1].writer.as_ref().unwrap();
    assert_eq!(writer.agent.as_deref(), Some("agent-a"));
    assert_eq!(writer.pid, std::process::id());

    let original = mount.call(&Request::Show { path: "a.txt".into(), version: Some(0) });
    assert_eq!(original, Response::Show { content: "one\ntwo\nthree\n".into() });
    assert_eq!(
        mount.call(&Request::Status { path: "a.txt".into() }),
        Response::Status { managed: true, version: Some(1) }
    );
}

#[test]
fn line_endings_and_a_missing_final_newline_survive() {
    let mount = Mount::start("line-edits-crlf");
    fs::write(mount.point.join("w.txt"), "a\r\nb").unwrap();
    mount.call(&edit("w.txt", None, vec![replace(2, 1, &["B", "c"])]));
    assert_eq!(fs::read(mount.point.join("w.txt")).unwrap(), b"a\r\nB\r\nc");
}

#[test]
fn files_that_cannot_be_managed_stay_ordinary() {
    let mount = Mount::start("line-edits-reject");
    fs::write(mount.point.join("bin"), b"\0\x01\x02").unwrap();
    assert_eq!(error_kind(mount.call(&edit("bin", None, vec![replace(1, 0, &["x"])]))), "not_text");
    let long = "x".repeat(5000);
    fs::write(mount.point.join("long.txt"), format!("{long}\n")).unwrap();
    assert_eq!(error_kind(mount.call(&edit("long.txt", None, vec![replace(1, 0, &["x"])]))), "too_large");
    let big = format!("{}\n", "y".repeat(4000)).repeat(80);
    fs::write(mount.point.join("big.txt"), &big).unwrap();
    assert_eq!(error_kind(mount.call(&edit("big.txt", None, vec![replace(1, 0, &["x"])]))), "too_large");
    for path in ["bin", "long.txt", "big.txt"] {
        let status = mount.call(&Request::Status { path: path.into() });
        assert_eq!(status, Response::Status { managed: false, version: None }, "{path}");
    }
    assert_eq!(fs::read(mount.point.join("big.txt")).unwrap(), big.as_bytes());
}

#[test]
fn bad_requests_change_nothing() {
    let mount = Mount::start("line-edits-bad");
    fs::write(mount.point.join("f.txt"), "1\n2\n").unwrap();
    assert_eq!(error_kind(mount.call(&edit("f.txt", None, vec![replace(9, 0, &["x"])]))), "bad_edit");
    assert_eq!(error_kind(mount.call(&edit("../escape", None, vec![]))), "bad_path");
    assert_eq!(error_kind(mount.call(&edit(".tlfs/control.sock", None, vec![]))), "bad_path");
    assert_eq!(error_kind(mount.call(&edit("missing.txt", None, vec![]))), "not_found");
    mount.call(&edit("f.txt", None, vec![replace(1, 1, &["one"])]));
    assert_eq!(error_kind(mount.call(&edit("f.txt", Some(9), vec![replace(2, 1, &["two"])]))), "unknown_version");
    assert_eq!(fs::read_to_string(mount.point.join("f.txt")).unwrap(), "one\n2\n");
}

#[test]
fn the_control_directory_is_invisible_in_the_mount() {
    let mount = Mount::start("line-edits-hidden");
    assert!(mount.backing.join(".tlfs").exists());
    let names: Vec<_> = fs::read_dir(&mount.point).unwrap().map(|e| e.unwrap().file_name()).collect();
    assert!(names.is_empty(), "{names:?}");
    assert_eq!(fs::metadata(mount.point.join(".tlfs")).unwrap_err().kind(), ErrorKind::NotFound);
    assert_eq!(fs::create_dir(mount.point.join(".tlfs")).unwrap_err().kind(), ErrorKind::PermissionDenied);
}
