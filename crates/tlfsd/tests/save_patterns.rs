use std::collections::BTreeMap;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::thread::sleep;
use std::time::Duration;

struct Mount {
    point: PathBuf,
    daemon: Child,
}

impl Mount {
    fn start(backing: &Path, point: &Path) -> Mount {
        let daemon = Command::new(env!("CARGO_BIN_EXE_tlfsd"))
            .arg(backing)
            .arg(point)
            .stderr(Stdio::inherit())
            .spawn()
            .expect("start tlfsd");
        let mount = Mount { point: point.to_path_buf(), daemon };
        for _ in 0..100 {
            let mounts = fs::read_to_string("/proc/self/mounts").unwrap();
            if mounts.lines().any(|line| {
                let f: Vec<&str> = line.split(' ').collect();
                f.get(1).copied() == point.to_str() && f.get(2).is_some_and(|t| t.starts_with("fuse"))
            }) {
                return mount;
            }
            sleep(Duration::from_millis(50));
        }
        panic!("tlfs did not mount on {}", point.display());
    }
}

impl Drop for Mount {
    fn drop(&mut self) {
        let _ = Command::new("fusermount3").arg("-u").arg(&self.point).status();
        let _ = self.daemon.wait();
    }
}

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
            if name.starts_with(".git/") || name == ".git" {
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
    let base = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!("save-patterns-{}", std::process::id()));
    let (backing, point, plain) = (base.join("backing"), base.join("mnt"), base.join("plain"));
    for dir in [&backing, &point, &plain] {
        fs::create_dir_all(dir).unwrap();
    }
    {
        let _mount = Mount::start(&backing, &point);
        for (name, script) in scenarios() {
            run(&point, &script);
            run(&plain, &script);
            assert_eq!(snapshot(&point), snapshot(&plain), "trees differ after {name}");
        }
        assert_eq!(snapshot(&point), snapshot(&backing), "mount and backing differ");
    }
    fs::remove_dir_all(&base).unwrap();
}
