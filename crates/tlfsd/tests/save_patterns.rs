use std::collections::BTreeMap;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::process::{Command, Stdio};

mod common;

use common::Mount;

fn have(program: &str) -> bool {
    Command::new("sh").arg("-c").arg(format!("command -v {program}")).stdout(Stdio::null()).status().unwrap().success()
}

fn run(dir: &Path, script: &str) {
    let status = Command::new("sh").arg("-c").arg(script).current_dir(dir).stdout(Stdio::null()).status().unwrap();
    assert!(status.success(), "`{script}` failed in {}", dir.display());
}

fn snapshot(dir: &Path) -> BTreeMap<String, (u32, Vec<u8>)> {
    let mut out = BTreeMap::new();
    let mut stack = vec![dir.to_path_buf()];
    while let Some(current) = stack.pop() {
        for entry in fs::read_dir(&current).unwrap() {
            let entry = entry.unwrap();
            let path = entry.path();
            let name = path.strip_prefix(dir).unwrap().to_string_lossy().into_owned();
            if [".git", ".tlfs"].iter().any(|skip| name == *skip || name.starts_with(&format!("{skip}/"))) {
                continue;
            }
            let meta = fs::symlink_metadata(&path).unwrap();
            let mode = meta.permissions().mode();
            if meta.is_dir() {
                stack.push(path);
                out.insert(name, (mode, Vec::new()));
            } else if meta.file_type().is_symlink() {
                out.insert(name, (mode, fs::read_link(&path).unwrap().into_os_string().into_encoded_bytes()));
            } else {
                out.insert(name, (mode, fs::read(&path).unwrap()));
            }
        }
    }
    out
}

fn scenarios() -> Vec<(&'static str, String)> {
    let mut list = vec![
        ("create", "printf 'a\\nb\\nc\\n' > f.txt && mkdir -p d/e && printf 'x\\n' > d/e/g.txt".to_string()),
        ("sed in place", "sed -i 's/b/B/' f.txt".to_string()),
        ("truncate rewrite", "c=$(cat f.txt); printf '%s\\nd\\n' \"$c\" > f.txt".to_string()),
        ("temp and rename", "tr a A < f.txt > f.tmp && mv f.tmp f.txt".to_string()),
        ("chmod and symlink", "chmod 600 f.txt && ln -s f.txt link && ln f.txt hard.txt".to_string()),
        ("append", "printf 'tail\\n' >> d/e/g.txt".to_string()),
        ("rename dir and remove", "mv d/e d/h && rm hard.txt && rmdir d/h 2>/dev/null || true".to_string()),
    ];
    if have("python3") {
        list.push((
            "python rewrite",
            "python3 -c 'p=\"f.txt\";s=open(p).read();open(p,\"w\").write(s.upper())'".into(),
        ));
    }
    if have("vim") {
        list.push(("vim save", "vim -u NONE -N -n -es -c '%s/A/a/' -c 'wq' f.txt".into()));
    }
    if have("git") {
        let git = "git -c user.name=t -c user.email=t@t";
        list.push((
            "git checkout",
            format!(
                "git init -q && {git} add f.txt && {git} commit -qm one && {}",
                "printf 'z\\n' > f.txt && git checkout -q -- f.txt"
            ),
        ));
    }
    list
}

#[test]
fn programs_see_an_ordinary_directory() {
    let mount = Mount::start("save-patterns");
    let plain = mount.base.join("plain");
    fs::create_dir_all(&plain).unwrap();
    for (name, script) in scenarios() {
        run(&mount.point, &script);
        run(&plain, &script);
        assert_eq!(snapshot(&mount.point), snapshot(&plain), "trees differ after {name}");
    }
    assert_eq!(snapshot(&mount.point), snapshot(&mount.backing), "mount and backing differ");
}
