use tlfs_engine::Writer;

fn read_proc(pid: u32, name: &str) -> Vec<u8> {
    std::fs::read(format!("/proc/{pid}/{name}")).unwrap_or_default()
}

fn process_of(pid: u32) -> u32 {
    String::from_utf8_lossy(&read_proc(pid, "status"))
        .lines()
        .find_map(|line| line.strip_prefix("Tgid:").and_then(|v| v.trim().parse().ok()))
        .unwrap_or(pid)
}

pub fn writer(uid: u32, pid: u32, requested_agent: Option<String>) -> Writer {
    let pid = process_of(pid);
    let program = String::from_utf8_lossy(&read_proc(pid, "comm")).trim_end().to_owned();
    let agent = requested_agent.or_else(|| {
        let prefix = format!("{}=", tlfs_proto::AGENT_ENV);
        read_proc(pid, "environ")
            .split(|&b| b == 0)
            .find_map(|var| var.strip_prefix(prefix.as_bytes()).map(|v| String::from_utf8_lossy(v).into_owned()))
    });
    Writer { uid, pid, program, agent }
}
