#![allow(dead_code)]

use std::fs;
use std::io::BufReader;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::thread::sleep;
use std::time::Duration;

use tlfs_proto::{Request, Response};

pub struct Mount {
    pub base: PathBuf,
    pub backing: PathBuf,
    pub point: PathBuf,
    daemon: Child,
}

fn mounted(point: &Path) -> bool {
    let mounts = fs::read_to_string("/proc/self/mounts").unwrap();
    mounts.lines().any(|line| {
        let fields: Vec<&str> = line.split(' ').collect();
        fields.get(1).copied() == point.to_str() && fields.get(2).is_some_and(|t| t.starts_with("fuse"))
    })
}

impl Mount {
    pub fn start(name: &str) -> Mount {
        Mount::start_with(name, &[])
    }

    pub fn start_with(name: &str, options: &[&str]) -> Mount {
        let base = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!("{name}-{}", std::process::id()));
        let (backing, point) = (base.join("backing"), base.join("mnt"));
        fs::create_dir_all(&backing).unwrap();
        fs::create_dir_all(&point).unwrap();
        let daemon = Mount::spawn(&backing, &point, options);
        let mount = Mount { base, backing, point, daemon };
        mount.wait_until_up();
        mount
    }

    fn spawn(backing: &Path, point: &Path, options: &[&str]) -> Child {
        Command::new(env!("CARGO_BIN_EXE_tlfsd"))
            .arg(backing)
            .arg(point)
            .args(options)
            .stderr(Stdio::inherit())
            .spawn()
            .expect("start tlfsd")
    }

    fn wait_until_up(&self) {
        for _ in 0..400 {
            if mounted(&self.point) && tlfs_proto::connect(&self.socket()).is_ok() {
                return;
            }
            sleep(Duration::from_millis(50));
        }
        panic!("tlfs did not come up on {}", self.point.display());
    }

    pub fn unmount(&mut self) {
        let _ = Command::new("fusermount3").arg("-u").arg(&self.point).status();
        let _ = self.daemon.wait();
    }

    pub fn kill(&mut self) {
        let _ = self.daemon.kill();
        let _ = self.daemon.wait();
        let _ = Command::new("fusermount3").arg("-u").arg(&self.point).status();
    }

    pub fn restart(&mut self, options: &[&str]) {
        self.daemon = Mount::spawn(&self.backing, &self.point, options);
        self.wait_until_up();
    }

    pub fn socket(&self) -> PathBuf {
        tlfs_proto::socket_in(&fs::canonicalize(&self.backing).unwrap())
    }

    pub fn call(&self, request: &Request) -> Response {
        let socket = self.socket();
        let stream = tlfs_proto::connect(&socket).unwrap();
        let mut writer = stream.try_clone().unwrap();
        tlfs_proto::send(&mut writer, request).unwrap();
        tlfs_proto::receive(&mut BufReader::new(stream)).unwrap().unwrap()
    }
}

impl Drop for Mount {
    fn drop(&mut self) {
        let _ = Command::new("fusermount3").arg("-u").arg(&self.point).status();
        let _ = self.daemon.wait();
        let _ = fs::remove_dir_all(&self.base);
    }
}
