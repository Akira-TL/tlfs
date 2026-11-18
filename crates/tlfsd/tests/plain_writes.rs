use std::fs;
use std::path::Path;
use std::process::{Command, Stdio};
use std::thread::sleep;
use std::time::Duration;

use tlfs_proto::{FileEdit, Replace, Request, Response, VersionEntry};

mod common;

use common::Mount;

fn edit(mount: &Mount, base: Option<u64>, start: usize, delete: usize, lines: &[&str]) -> Response {
    let replaces = vec![Replace { start, delete, lines: lines.iter().map(|s| s.to_string()).collect() }];
    mount.call(&Request::Edit {
        agent: Some("agent".into()),
        files: vec![FileEdit { path: "f.txt".into(), base, replaces }],
    })
}

fn log(mount: &Mount) -> Vec<VersionEntry> {
    match mount.call(&Request::Log { path: "f.txt".into() }) {
        Response::Log { versions } => versions,
        _ => Vec::new(),
    }
}

fn wait_for_versions(mount: &Mount, count: usize) -> Vec<VersionEntry> {
    for _ in 0..200 {
        let versions = log(mount);
        if versions.len() >= count {
            return versions;
        }
        sleep(Duration::from_millis(25));
    }
    panic!("expected {count} versions, have {:?}", log(mount));
}

fn managed(mount: &Mount, path: &str) -> bool {
    matches!(mount.call(&Request::Status { path: path.into() }), Response::Status { managed: true, .. })
}

fn have(program: &str) -> bool {
    Command::new("sh").arg("-c").arg(format!("command -v {program}")).stdout(Stdio::null()).status().unwrap().success()
}

fn run(dir: &Path, script: &str) {
    let status = Command::new("sh").arg("-c").arg(script).current_dir(dir).stdout(Stdio::null()).status().unwrap();
    assert!(status.success(), "`{script}` failed");
}

fn managed_file(name: &str) -> Mount {
    let mount = Mount::start(name);
    fs::write(mount.point.join("f.txt"), "a\nb\nc\n").unwrap();
    assert!(matches!(edit(&mount, None, 1, 0, &["top"]), Response::Edited { .. }));
    mount
}

#[test]
fn a_rewrite_through_the_mount_becomes_a_version() {
    let mount = managed_file("plain-rewrite");
    fs::write(mount.point.join("f.txt"), "top\na\nB\nc\n").unwrap();
    let versions = wait_for_versions(&mount, 3);
    assert_eq!(versions[2].origin, "external");
    let writer = versions[2].writer.as_ref().unwrap();
    assert_eq!(writer.pid, std::process::id());
    assert!(managed(&mount, "f.txt"));
}

#[test]
fn every_common_way_of_saving_is_seen() {
    let mount = managed_file("plain-save-patterns");
    let mut scripts = vec![
        ("sed", "sed -i 's/b/B/' f.txt".to_string()),
        ("mv", "tr a A < f.txt > f.tmp && mv f.tmp f.txt".to_string()),
    ];
    if have("vim") {
        scripts.push(("vim", "vim -u NONE -N -n -es -c '%s/c/C/' -c 'wq' f.txt".into()));
    }
    if have("git") {
        let git = "git -c user.name=t -c user.email=t@t";
        let before = log(&mount).len();
        run(&mount.point, &format!("git init -q && {git} add f.txt && {git} commit -qm x && printf 'z\\n' >> f.txt"));
        wait_for_versions(&mount, before + 1);
        scripts.push(("git", "git checkout -q -- f.txt".into()));
    }
    for (program, script) in scripts {
        let before = log(&mount).len();
        run(&mount.point, &script);
        let versions = wait_for_versions(&mount, before + 1);
        let last = versions.last().unwrap();
        assert_eq!(last.origin, "external", "{program}");
        assert_eq!(last.writer.as_ref().map(|w| w.program.as_str()), Some(program));
        assert!(managed(&mount, "f.txt"), "{program}");
        assert_eq!(
            mount.call(&Request::Show { path: "f.txt".into(), version: None }),
            Response::Show { content: fs::read_to_string(mount.point.join("f.txt")).unwrap() },
            "{program}"
        );
    }
}

#[test]
fn unchanged_lines_keep_their_identity_across_a_plain_write() {
    let mount = managed_file("plain-identity");
    fs::write(mount.point.join("f.txt"), "top\na\nb\nC\n").unwrap();
    wait_for_versions(&mount, 3);
    let Response::Edited { files } = edit(&mount, Some(1), 2, 1, &["A"]) else { panic!() };
    assert!(files[0].conflicts.is_empty(), "{:?}", files[0].conflicts);
    assert_eq!(fs::read_to_string(mount.point.join("f.txt")).unwrap(), "top\nA\nb\nC\n");
}

#[test]
fn writing_binary_releases_the_file_and_plain_files_stay_plain() {
    let mount = managed_file("plain-release");
    fs::write(mount.point.join("f.txt"), b"\0\x01binary").unwrap();
    for _ in 0..200 {
        if !managed(&mount, "f.txt") {
            break;
        }
        sleep(Duration::from_millis(25));
    }
    assert!(!managed(&mount, "f.txt"));
    fs::write(mount.point.join("other.txt"), "x\n").unwrap();
    fs::write(mount.point.join("other.txt"), "y\n").unwrap();
    sleep(Duration::from_millis(200));
    assert!(!managed(&mount, "other.txt"));
}
