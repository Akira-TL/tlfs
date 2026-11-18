use std::path::PathBuf;

#[test]
fn sockets_work_past_the_sun_path_limit() {
    let root = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!("socket-{}", std::process::id()));
    let dir = root.join("a".repeat(60)).join("b".repeat(60));
    std::fs::create_dir_all(&dir).unwrap();
    let socket = dir.join(tlfs_proto::SOCKET_NAME);
    assert!(socket.as_os_str().len() > 108);
    let listener = tlfs_proto::listen(&socket).unwrap();
    let client = std::thread::spawn(move || tlfs_proto::connect(&socket).map(|_| ()));
    listener.accept().unwrap();
    client.join().unwrap().unwrap();
    std::fs::remove_dir_all(root).unwrap();
}
