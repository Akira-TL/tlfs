use std::fs;
use std::sync::Arc;

use tlfs_proto::{ConflictInfo, Edited, FileEdit, Replace, Request, Response, Take};

mod common;

use common::Mount;

fn edit(agent: &str, base: u64, start: usize, delete: usize, lines: &[&str]) -> Request {
    let replaces = vec![Replace { start, delete, lines: lines.iter().map(|s| s.to_string()).collect() }];
    Request::Edit {
        agent: Some(agent.into()),
        files: vec![FileEdit { path: "f.txt".into(), base: Some(base), replaces }],
    }
}

fn edited(response: Response) -> Edited {
    match response {
        Response::Edited { mut files } => files.remove(0),
        other => panic!("expected an edit result, got {other:?}"),
    }
}

fn unresolved(mount: &Mount) -> Vec<ConflictInfo> {
    match mount.call(&Request::Conflicts { path: "f.txt".into() }) {
        Response::Conflicts { conflicts } => conflicts.into_iter().filter(|c| !c.resolved).collect(),
        other => panic!("expected conflicts, got {other:?}"),
    }
}

fn read(mount: &Mount) -> String {
    fs::read_to_string(mount.point.join("f.txt")).unwrap()
}

#[test]
fn edits_from_one_base_to_different_lines_both_land() {
    let mount = Mount::start("merge-different-lines");
    fs::write(mount.point.join("f.txt"), "a\nb\nc\n").unwrap();
    edited(mount.call(&edit("one", 0, 1, 1, &["A"])));
    let second = edited(mount.call(&edit("two", 0, 3, 1, &["C"])));
    assert!(second.created && second.conflicts.is_empty());
    assert_eq!(read(&mount), "A\nb\nC\n");
}

#[test]
fn a_clash_is_held_back_then_settled() {
    let mount = Mount::start("merge-clash");
    fs::write(mount.point.join("f.txt"), "a\nb\nc\n").unwrap();
    edited(mount.call(&edit("one", 0, 2, 1, &["B-one"])));
    let second = edited(mount.call(&Request::Edit {
        agent: Some("two".into()),
        files: vec![FileEdit {
            path: "f.txt".into(),
            base: Some(0),
            replaces: vec![
                Replace { start: 2, delete: 1, lines: vec!["B-two".into()] },
                Replace { start: 4, delete: 0, lines: vec!["d".into()] },
            ],
        }],
    }));
    assert_eq!(read(&mount), "a\nB-one\nc\nd\n");
    let [conflict] = second.conflicts.as_slice() else { panic!("{:?}", second.conflicts) };
    assert_eq!((conflict.start, conflict.delete), (2, 1));
    assert_eq!(conflict.ours, ["B-two"]);
    assert_eq!(conflict.theirs, ["B-one"]);
    assert_eq!(conflict.writer.as_ref().and_then(|w| w.agent.as_deref()), Some("two"));
    assert_eq!(unresolved(&mount).len(), 1);

    let settled = edited(mount.call(&Request::Resolve { path: "f.txt".into(), id: conflict.id, take: Take::Ours }));
    assert!(settled.created);
    assert_eq!(read(&mount), "a\nB-two\nc\nd\n");
    assert!(unresolved(&mount).is_empty());
}

#[test]
fn saving_again_from_the_newest_version_settles_a_clash() {
    let mount = Mount::start("merge-resave");
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    let first = edited(mount.call(&edit("one", 0, 1, 1, &["one"])));
    let clash = edited(mount.call(&edit("two", 0, 1, 1, &["two"])));
    assert!(!clash.created && clash.version == first.version);
    assert_eq!(unresolved(&mount).len(), 1);
    edited(mount.call(&edit("two", first.version, 1, 1, &["one and two"])));
    assert!(unresolved(&mount).is_empty());
    assert_eq!(read(&mount), "one and two\n");
}

#[test]
fn many_writers_at_once_lose_nothing() {
    let mount = Arc::new(Mount::start("merge-many"));
    fs::write(mount.point.join("f.txt"), "head\n").unwrap();
    edited(mount.call(&edit("setup", 0, 2, 0, &["tail"])));
    let threads: Vec<_> = (0..8)
        .map(|n| {
            let mount = Arc::clone(&mount);
            std::thread::spawn(move || edited(mount.call(&edit(&format!("w{n}"), 1, 2, 0, &[&format!("line {n}")]))))
        })
        .collect();
    for thread in threads {
        let result = thread.join().unwrap();
        assert!(result.created && result.conflicts.is_empty(), "{result:?}");
    }
    let text = read(&mount);
    for n in 0..8 {
        assert!(text.contains(&format!("line {n}\n")), "{text}");
    }
    assert!(text.starts_with("head\n") && text.ends_with("tail\n"), "{text}");
    let Response::Log { versions } = mount.call(&Request::Log { path: "f.txt".into() }) else { panic!() };
    assert_eq!(versions.len(), 10);
    assert!(versions.iter().all(|v| v.origin != "external"));
}
