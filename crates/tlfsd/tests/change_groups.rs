use std::fs;
use std::os::unix::fs::PermissionsExt;

use tlfs_proto::{Edited, FileEdit, Replace, Request, Response};

mod common;

use common::Mount;

fn change(path: &str, base: Option<u64>, start: usize, delete: usize, lines: &[&str]) -> FileEdit {
    let replaces = vec![Replace { start, delete, lines: lines.iter().map(|s| s.to_string()).collect() }];
    FileEdit { path: path.into(), base, replaces }
}

fn apply(mount: &Mount, files: Vec<FileEdit>) -> Response {
    mount.call(&Request::Edit { agent: Some("refactor".into()), files })
}

fn edited(response: Response) -> Vec<Edited> {
    match response {
        Response::Edited { files } => files,
        other => panic!("expected edits, got {other:?}"),
    }
}

fn read(mount: &Mount, path: &str) -> String {
    fs::read_to_string(mount.point.join(path)).unwrap()
}

fn versions(mount: &Mount, path: &str) -> usize {
    match mount.call(&Request::Log { path: path.into() }) {
        Response::Log { versions } => versions.len(),
        _ => 0,
    }
}

fn setup(name: &str) -> Mount {
    let mount = Mount::start(name);
    fs::write(mount.point.join("lib.rs"), "fn f() {}\n").unwrap();
    fs::write(mount.point.join("main.rs"), "f();\n").unwrap();
    mount
}

#[test]
fn a_signature_change_and_its_callers_land_together() {
    let mount = setup("groups-together");
    let files = edited(apply(
        &mount,
        vec![change("lib.rs", None, 1, 1, &["fn f(x: u8) {}"]), change("main.rs", None, 1, 1, &["f(1);"])],
    ));
    let groups: Vec<Option<u64>> = files.iter().map(|f| f.group).collect();
    assert!(groups[0].is_some() && groups[0] == groups[1], "{groups:?}");
    assert_eq!((read(&mount, "lib.rs"), read(&mount, "main.rs")), ("fn f(x: u8) {}\n".into(), "f(1);\n".into()));
    let Response::Log { versions } = mount.call(&Request::Log { path: "main.rs".into() }) else { panic!() };
    assert_eq!(versions.last().unwrap().group, groups[0]);
}

#[test]
fn one_bad_file_stops_the_whole_request() {
    let mount = setup("groups-atomic");
    edited(apply(&mount, vec![change("lib.rs", None, 1, 1, &["fn f() { }"])]));
    let before = versions(&mount, "lib.rs");
    let response =
        apply(&mount, vec![change("lib.rs", None, 1, 1, &["fn g() {}"]), change("main.rs", None, 9, 0, &["x"])]);
    assert!(
        matches!(&response, Response::Error { kind, message } if kind == "bad_edit" && message.starts_with("main.rs")),
        "{response:?}"
    );
    assert_eq!(read(&mount, "lib.rs"), "fn f() { }\n");
    assert_eq!(versions(&mount, "lib.rs"), before);
    assert_eq!(versions(&mount, "main.rs"), 0);

    fs::set_permissions(mount.point.join("main.rs"), fs::Permissions::from_mode(0o444)).unwrap();
    let response =
        apply(&mount, vec![change("lib.rs", None, 1, 1, &["fn h() {}"]), change("main.rs", None, 1, 1, &["h();"])]);
    assert!(matches!(&response, Response::Error { kind, .. } if kind == "permission"), "{response:?}");
    assert_eq!(read(&mount, "lib.rs"), "fn f() { }\n");
}

#[test]
fn a_group_is_undone_on_every_file() {
    let mount = setup("groups-undo");
    edited(apply(
        &mount,
        vec![change("lib.rs", None, 1, 1, &["fn f() { }"]), change("main.rs", None, 1, 1, &["f( );"])],
    ));
    let group = edited(apply(
        &mount,
        vec![change("lib.rs", None, 1, 1, &["fn g() {}"]), change("main.rs", None, 1, 1, &["g();"])],
    ))[0]
        .group
        .unwrap();
    let undone = edited(mount.call(&Request::UndoGroup { group }));
    assert_eq!(undone.len(), 2);
    assert_eq!((read(&mount, "lib.rs"), read(&mount, "main.rs")), ("fn f() { }\n".into(), "f( );\n".into()));
    let unknown = mount.call(&Request::UndoGroup { group: 999 });
    assert!(matches!(unknown, Response::Error { kind, .. } if kind == "unknown_group"));
}

#[test]
fn a_clash_in_one_file_does_not_hold_back_the_others() {
    let mount = setup("groups-clash");
    edited(apply(&mount, vec![change("lib.rs", None, 1, 0, &["// header"])]));
    edited(apply(&mount, vec![change("lib.rs", Some(1), 1, 1, &["// mine"])]));
    let files = edited(apply(
        &mount,
        vec![change("lib.rs", Some(1), 1, 1, &["// theirs"]), change("main.rs", None, 1, 1, &["f(2);"])],
    ));
    assert_eq!(files[0].conflicts.len(), 1);
    assert!(files[1].created && files[1].conflicts.is_empty());
    assert_eq!((read(&mount, "lib.rs"), read(&mount, "main.rs")), ("// mine\nfn f() {}\n".into(), "f(2);\n".into()));
}
