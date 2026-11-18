mod attr;
mod control;
mod fs;
mod handles;
mod identity;
mod nodes;
mod persist;

use std::path::PathBuf;
use std::process::ExitCode;
use std::time::Duration;

use fuser::{Config, MountOption};

struct Args {
    backing: PathBuf,
    mountpoint: PathBuf,
    passthrough: bool,
    allow_other: bool,
    writeback: Duration,
    memory_limit: usize,
    min_free_percent: u64,
}

const USAGE: &str = concat!(
    "usage: tlfsd <backing-dir> <mountpoint> [--passthrough] [--allow-other]",
    " [--writeback SECONDS] [--memory-limit BYTES] [--min-free-percent N]"
);

fn default_memory_limit() -> usize {
    let total_kib = std::fs::read_to_string("/proc/meminfo")
        .ok()
        .and_then(|info| {
            info.lines().find_map(|l| l.strip_prefix("MemTotal:").map(|v| v.trim().trim_end_matches(" kB").to_owned()))
        })
        .and_then(|v| v.parse::<usize>().ok())
        .unwrap_or(0);
    (total_kib * 1024 / 20).clamp(16 << 20, 1 << 30)
}

fn parse_args() -> Result<Args, String> {
    let mut positional = Vec::new();
    let mut passthrough = false;
    let mut allow_other = false;
    let mut writeback = Duration::from_secs(5);
    let mut memory_limit = default_memory_limit();
    let mut min_free_percent = 5;
    let mut args = std::env::args_os().skip(1);
    while let Some(arg) = args.next() {
        let mut value = |name: &str| -> Result<u64, String> {
            let raw = args.next().ok_or_else(|| format!("{name} needs a value"))?;
            raw.to_str().and_then(|v| v.parse().ok()).ok_or_else(|| format!("{name} wants a number"))
        };
        match arg.to_str() {
            Some("--passthrough") => passthrough = true,
            Some("--allow-other") => allow_other = true,
            Some("--writeback") => writeback = Duration::from_secs(value("--writeback")?.max(1)),
            Some("--memory-limit") => memory_limit = value("--memory-limit")? as usize,
            Some("--min-free-percent") => min_free_percent = value("--min-free-percent")?.min(100),
            Some(flag) if flag.starts_with("--") => return Err(format!("unknown option {flag}")),
            _ => positional.push(PathBuf::from(arg)),
        }
    }
    let [backing, mountpoint]: [PathBuf; 2] = positional.try_into().map_err(|_| USAGE)?;
    Ok(Args { backing, mountpoint, passthrough, allow_other, writeback, memory_limit, min_free_percent })
}

fn main() -> ExitCode {
    let args = match parse_args() {
        Ok(args) => args,
        Err(message) => {
            eprintln!("tlfsd: {message}");
            return ExitCode::from(2);
        }
    };
    let backing = match std::fs::canonicalize(&args.backing) {
        Ok(path) if !path.to_string_lossy().contains(',') => path,
        Ok(path) => {
            eprintln!("tlfsd: {} contains a comma, which mount options cannot carry", path.display());
            return ExitCode::from(2);
        }
        Err(err) => {
            eprintln!("tlfsd: cannot open {}: {err}", args.backing.display());
            return ExitCode::FAILURE;
        }
    };
    let socket = tlfs_proto::socket_in(&backing);
    let filesystem = match fs::Tlfs::new(&backing, args.passthrough) {
        Ok(filesystem) => filesystem,
        Err(err) => {
            eprintln!("tlfsd: cannot open {}: {err}", args.backing.display());
            return ExitCode::FAILURE;
        }
    };
    let mut config = Config::default();
    config.mount_options = vec![
        MountOption::FSName(format!("{}{}", tlfs_proto::FSNAME_PREFIX, socket.display())),
        MountOption::Subtype("tlfs".into()),
        MountOption::DefaultPermissions,
    ];
    if args.allow_other {
        config.acl = fuser::SessionACL::All;
    }
    eprintln!(
        "tlfsd: mounting {} on {} (passthrough {})",
        args.backing.display(),
        args.mountpoint.display(),
        if args.passthrough { "on" } else { "off" }
    );
    let nodes = filesystem.shared_nodes();
    let save_hook = filesystem.save_hook();
    let store = match persist::Store::new(backing.join(tlfs_proto::CONTROL_DIR).join("store")) {
        Ok(store) => store,
        Err(err) => {
            eprintln!("tlfsd: cannot open the version store: {err}");
            return ExitCode::FAILURE;
        }
    };
    let persistence = control::Persistence {
        store,
        writeback: args.writeback,
        memory_limit: args.memory_limit,
        min_free_percent: args.min_free_percent,
    };
    let session = match fuser::spawn_mount(filesystem, &args.mountpoint, &config) {
        Ok(session) => session,
        Err(err) => {
            eprintln!("tlfsd: mount failed: {err}");
            return ExitCode::FAILURE;
        }
    };
    let control = match control::Control::start(&socket, nodes, session.notifier(), persistence) {
        Ok(control) => control,
        Err(err) => {
            eprintln!("tlfsd: cannot start the control socket at {}: {err}", socket.display());
            let _ = session.umount_and_join();
            return ExitCode::FAILURE;
        }
    };
    let hook: std::sync::Arc<dyn fs::SaveHook> = control.clone();
    let _ = save_hook.set(hook);
    let ended = session.join();
    if let Err(err) = control.flush() {
        eprintln!("tlfsd: writing the version store at exit failed: {err}");
    }
    match ended {
        Ok(()) => ExitCode::SUCCESS,
        Err(err) => {
            eprintln!("tlfsd: session ended: {err}");
            ExitCode::FAILURE
        }
    }
}
