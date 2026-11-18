use std::io::{BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use tlfs_proto::{Change, ConflictInfo, FileEdit, Replace, Request, Response, Take, VersionEntry};

const USAGE: &str = "usage:
  tlfs status <file>
  tlfs log <file>
  tlfs show <file> [--version N]
  tlfs conflicts <file>
  tlfs watch <path inside the mount>
  tlfs resolve <file> <conflict-id> --take ours|theirs
  tlfs edit <file> --at LINE [--delete COUNT] [--base N] [--agent NAME] [--line TEXT]... [--stdin]";

struct Target {
    socket: PathBuf,
    path: String,
}

fn locate(file: &str) -> Result<Target, String> {
    let file = Path::new(file);
    let absolute = match std::fs::canonicalize(file) {
        Ok(absolute) => absolute,
        Err(_) => {
            let name = file.file_name().ok_or_else(|| format!("{} names no file", file.display()))?;
            let parent = match file.parent() {
                Some(parent) if !parent.as_os_str().is_empty() => parent,
                _ => Path::new("."),
            };
            std::fs::canonicalize(parent).map_err(|e| format!("{}: {e}", parent.display()))?.join(name)
        }
    };
    let mounts = std::fs::read_to_string("/proc/self/mounts").map_err(|e| format!("/proc/self/mounts: {e}"))?;
    let mount = tlfs_proto::find_mount(&absolute, &mounts)
        .ok_or_else(|| format!("{} is not inside a tlfs mount", absolute.display()))?;
    let relative = absolute.strip_prefix(&mount.mountpoint).map_err(|e| e.to_string())?;
    Ok(Target { socket: mount.socket, path: relative.to_string_lossy().into_owned() })
}

fn call(socket: &Path, request: &Request) -> Result<Response, String> {
    let stream = tlfs_proto::connect(socket).map_err(|e| format!("{}: {e}", socket.display()))?;
    let mut writer = stream.try_clone().map_err(|e| e.to_string())?;
    tlfs_proto::send(&mut writer, request).map_err(|e| e.to_string())?;
    tlfs_proto::receive(&mut BufReader::new(stream))
        .map_err(|e| e.to_string())?
        .ok_or_else(|| "the daemon closed the connection".to_owned())
}

struct Options {
    values: Vec<(String, String)>,
    flags: Vec<String>,
}

impl Options {
    fn parse(args: &[String], with_value: &[&str], flags: &[&str]) -> Result<Options, String> {
        let mut options = Options { values: Vec::new(), flags: Vec::new() };
        let mut iter = args.iter();
        while let Some(arg) = iter.next() {
            if with_value.contains(&arg.as_str()) {
                let value = iter.next().ok_or_else(|| format!("{arg} needs a value"))?;
                options.values.push((arg.clone(), value.clone()));
            } else if flags.contains(&arg.as_str()) {
                options.flags.push(arg.clone());
            } else {
                return Err(format!("unexpected argument {arg}"));
            }
        }
        Ok(options)
    }

    fn all(&self, name: &str) -> impl Iterator<Item = &str> {
        self.values.iter().filter(move |(key, _)| key == name).map(|(_, value)| value.as_str())
    }

    fn one(&self, name: &str) -> Option<&str> {
        self.all(name).last()
    }

    fn number(&self, name: &str) -> Result<Option<u64>, String> {
        self.one(name).map(|v| v.parse().map_err(|_| format!("{name} wants a number, got {v}"))).transpose()
    }

    fn has(&self, name: &str) -> bool {
        self.flags.iter().any(|flag| flag == name)
    }
}

fn edit_request(path: String, options: &Options) -> Result<Request, String> {
    let start = options.number("--at")?.ok_or("edit needs --at LINE")? as usize;
    let delete = options.number("--delete")?.unwrap_or(0) as usize;
    let mut lines: Vec<String> = options.all("--line").map(str::to_owned).collect();
    if options.has("--stdin") {
        let mut input = String::new();
        std::io::stdin().read_to_string(&mut input).map_err(|e| e.to_string())?;
        lines.extend(input.lines().map(str::to_owned));
    }
    Ok(Request::Edit {
        agent: options.one("--agent").map(str::to_owned),
        files: vec![FileEdit {
            path,
            base: options.number("--base")?,
            replaces: vec![Replace { start, delete, lines }],
        }],
    })
}

fn print_log(versions: &[VersionEntry]) {
    for v in versions {
        let writer = match &v.writer {
            Some(w) => {
                let agent = w.agent.as_deref().map(|a| format!(" agent={a}")).unwrap_or_default();
                format!("uid={} pid={} {}{agent}", w.uid, w.pid, w.program)
            }
            None => "unknown writer".to_owned(),
        };
        println!("{:>5}  {}  {:<10}  {writer}", v.number, v.unix_time, v.origin);
    }
}

fn print_conflict(c: &ConflictInfo) {
    let state = if c.resolved { "resolved" } else { "unresolved" };
    let who = c.writer.as_ref().map(|w| w.agent.clone().unwrap_or_else(|| w.program.clone())).unwrap_or_default();
    println!(
        "conflict {} ({state}): {} lines {}..+{} of version {} clash with version {} [{who}]",
        c.id, c.path, c.start, c.delete, c.base, c.against
    );
    for line in &c.theirs {
        println!("  kept     | {line}");
    }
    for line in &c.ours {
        println!("  held back| {line}");
    }
}

fn print_event(change: Change, conflict: &ConflictInfo) {
    let word = match change {
        Change::Added => "new",
        Change::Resolved => "settled",
    };
    print!("{word} ");
    print_conflict(conflict);
    let _ = std::io::stdout().flush();
}

fn watch(socket: &Path) -> Result<(), String> {
    let stream = tlfs_proto::connect(socket).map_err(|e| format!("{}: {e}", socket.display()))?;
    let mut writer = stream.try_clone().map_err(|e| e.to_string())?;
    tlfs_proto::send(&mut writer, &Request::Watch).map_err(|e| e.to_string())?;
    let mut reader = BufReader::new(stream);
    while let Some(response) = tlfs_proto::receive::<Response>(&mut reader).map_err(|e| e.to_string())? {
        match response {
            Response::Watching => eprintln!("watching {}", socket.display()),
            Response::Event { change, conflict } => print_event(change, &conflict),
            Response::Error { kind, message } => return Err(format!("{kind}: {message}")),
            _ => {}
        }
    }
    Ok(())
}

fn run(args: &[String]) -> Result<(), String> {
    let (command, file, rest) = match args {
        [command, file, rest @ ..] => (command.as_str(), file.as_str(), rest),
        _ => return Err(USAGE.to_owned()),
    };
    let target = locate(file)?;
    if command == "watch" {
        Options::parse(rest, &[], &[])?;
        return watch(&target.socket);
    }
    let request = match command {
        "status" => {
            Options::parse(rest, &[], &[])?;
            Request::Status { path: target.path }
        }
        "log" => {
            Options::parse(rest, &[], &[])?;
            Request::Log { path: target.path }
        }
        "show" => {
            let options = Options::parse(rest, &["--version"], &[])?;
            Request::Show { path: target.path, version: options.number("--version")? }
        }
        "conflicts" => {
            Options::parse(rest, &[], &[])?;
            Request::Conflicts { path: target.path }
        }
        "resolve" => {
            let (id, rest) = rest.split_first().ok_or("resolve needs a conflict id")?;
            let id = id.parse().map_err(|_| format!("{id} is not a conflict id"))?;
            let options = Options::parse(rest, &["--take"], &[])?;
            let take = match options.one("--take") {
                Some("ours") => Take::Ours,
                Some("theirs") => Take::Theirs,
                _ => return Err("resolve needs --take ours or --take theirs".to_owned()),
            };
            Request::Resolve { path: target.path, id, take }
        }
        "edit" => {
            let options = Options::parse(rest, &["--at", "--delete", "--base", "--agent", "--line"], &["--stdin"])?;
            edit_request(target.path, &options)?
        }
        _ => return Err(USAGE.to_owned()),
    };
    match call(&target.socket, &request)? {
        Response::Status { managed: true, version: Some(v) } => println!("managed, version {v}"),
        Response::Status { .. } => println!("not managed"),
        Response::Log { versions } => print_log(&versions),
        Response::Show { content } => {
            std::io::stdout().write_all(content.as_bytes()).map_err(|e| e.to_string())?;
        }
        Response::Edited { files } => {
            for edited in files {
                let note = if edited.created { "" } else { " (unchanged)" };
                println!("{}: version {}{note}", edited.path, edited.version);
                if edited.same_gap_inserts > 0 {
                    println!(
                        "note: {} insertion(s) landed where another writer also inserted",
                        edited.same_gap_inserts
                    );
                }
                edited.conflicts.iter().for_each(print_conflict);
            }
        }
        Response::Conflicts { conflicts } => conflicts.iter().for_each(print_conflict),
        Response::Watching => {}
        Response::Event { change, conflict } => print_event(change, &conflict),
        Response::Error { kind, message } => return Err(format!("{kind}: {message}")),
    }
    Ok(())
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match run(&args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("tlfs: {message}");
            ExitCode::FAILURE
        }
    }
}
