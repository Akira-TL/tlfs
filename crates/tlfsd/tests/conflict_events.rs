use std::fs;
use std::io::BufReader;
use std::os::unix::net::UnixStream;
use std::time::Duration;

use tlfs_proto::{Change, ConflictInfo, FileEdit, Replace, Request, Response, Take};

mod common;

use common::Mount;

fn edit(agent: &str, base: u64, line: &str) -> Request {
    let replaces = vec![Replace { start: 1, delete: 1, lines: vec![line.into()] }];
    Request::Edit {
        agent: Some(agent.into()),
        files: vec![FileEdit { path: "f.txt".into(), base: Some(base), replaces }],
    }
}

struct Watcher {
    reader: BufReader<UnixStream>,
}

impl Watcher {
    fn start(mount: &Mount) -> Watcher {
        let stream = tlfs_proto::connect(&mount.socket()).unwrap();
        stream.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        let mut writer = stream.try_clone().unwrap();
        tlfs_proto::send(&mut writer, &Request::Watch).unwrap();
        let mut watcher = Watcher { reader: BufReader::new(stream) };
        assert_eq!(watcher.next(), Response::Watching);
        watcher
    }

    fn next(&mut self) -> Response {
        tlfs_proto::receive(&mut self.reader).unwrap().unwrap()
    }

    fn event(&mut self) -> (Change, ConflictInfo) {
        match self.next() {
            Response::Event { change, conflict } => (change, conflict),
            other => panic!("expected an event, got {other:?}"),
        }
    }
}

#[test]
fn watchers_hear_about_conflicts_as_they_come_and_go() {
    let mount = Mount::start("conflict-events");
    fs::write(mount.point.join("f.txt"), "a\n").unwrap();
    let mut first = Watcher::start(&mount);
    let mut second = Watcher::start(&mount);

    mount.call(&edit("one", 0, "one"));
    let Response::Edited { files } = mount.call(&edit("two", 0, "two")) else { panic!() };
    let id = files[0].conflicts[0].id;

    for watcher in [&mut first, &mut second] {
        let (change, conflict) = watcher.event();
        assert_eq!(change, Change::Added);
        assert_eq!((conflict.id, conflict.path.as_str(), conflict.resolved), (id, "f.txt", false));
        assert_eq!(conflict.ours, ["two"]);
        assert_eq!(conflict.theirs, ["one"]);
        assert_eq!(conflict.writer.and_then(|w| w.agent).as_deref(), Some("two"));
    }

    mount.call(&Request::Resolve { path: "f.txt".into(), id, take: Take::Theirs });
    for watcher in [&mut first, &mut second] {
        let (change, conflict) = watcher.event();
        assert_eq!((change, conflict.id, conflict.resolved), (Change::Resolved, id, true));
    }

    drop(second);
    mount.call(&edit("three", 0, "three"));
    let (change, _) = first.event();
    assert_eq!(change, Change::Added);
}
