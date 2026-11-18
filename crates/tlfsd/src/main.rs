mod attr;
mod control;
mod fs;
mod handles;
mod nodes;

use std::path::PathBuf;
use std::process::ExitCode;

use fuser::{Config, MountOption};

struct Args {
    backing: PathBuf,
    mountpoint: PathBuf,
    passthrough: bool,
    allow_other: bool,
}

fn parse_args() -> Result<Args, String> {
    let mut positional = Vec::new();
    let mut passthrough = false;
    let mut allow_other = false;
    for arg in std::env::args_os().skip(1) {
        match arg.to_str() {
            Some("--passthrough") => passthrough = true,
            Some("--allow-other") => allow_other = true,
            Some(flag) if flag.starts_with("--") => return Err(format!("unknown option {flag}")),
            _ => positional.push(PathBuf::from(arg)),
        }
    }
    let [backing, mountpoint]: [PathBuf; 2] =
        positional.try_into().map_err(|_| "usage: tlfsd <backing-dir> <mountpoint> [--passthrough] [--allow-other]")?;
    Ok(Args { backing, mountpoint, passthrough, allow_other })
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
    let session = match fuser::spawn_mount(filesystem, &args.mountpoint, &config) {
        Ok(session) => session,
        Err(err) => {
            eprintln!("tlfsd: mount failed: {err}");
            return ExitCode::FAILURE;
        }
    };
    if let Err(err) = control::Control::start(&socket, nodes, session.notifier()) {
        eprintln!("tlfsd: cannot listen on {}: {err}", socket.display());
        let _ = session.umount_and_join();
        return ExitCode::FAILURE;
    }
    match session.join() {
        Ok(()) => ExitCode::SUCCESS,
        Err(err) => {
            eprintln!("tlfsd: session ended: {err}");
            ExitCode::FAILURE
        }
    }
}
