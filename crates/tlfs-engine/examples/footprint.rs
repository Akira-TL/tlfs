use std::collections::BTreeMap;
use std::process::ExitCode;

use tlfs_engine::text::BLOCK_SIZE;
use tlfs_engine::{Engine, EngineFlush, Replace};

struct Lcg(u64);

impl Lcg {
    fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        self.0 >> 33
    }

    fn below(&mut self, n: usize) -> usize {
        (self.next() % n as u64) as usize
    }

    fn pick<T: Copy>(&mut self, items: &[T]) -> T {
        items[self.below(items.len())]
    }
}

#[derive(Default)]
struct Disk {
    blocks: BTreeMap<u64, u32>,
    log: BTreeMap<u64, usize>,
}

impl Disk {
    fn write(&mut self, flush: EngineFlush) {
        for (key, file) in flush.files {
            if file.rewrite {
                self.blocks.remove(&key);
                self.log.remove(&key);
            }
            let top = file.blocks.iter().map(|(index, _)| index + 1).max().unwrap_or(0);
            let blocks = self.blocks.entry(key).or_default();
            *blocks = (*blocks).max(top);
            *self.log.entry(key).or_default() += file.log.len();
        }
    }

    fn bytes(&self) -> usize {
        self.blocks.values().map(|b| *b as usize * BLOCK_SIZE).sum::<usize>() + self.log.values().sum::<usize>()
    }
}

fn kib(bytes: usize) -> String {
    format!("{:.0} KiB", bytes as f64 / 1024.0)
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let [path, saves @ ..] = args.as_slice() else {
        eprintln!("usage: footprint <text file> [saves, default 200]");
        return ExitCode::from(2);
    };
    let saves: usize = saves.first().and_then(|s| s.parse().ok()).unwrap_or(200);
    let original = match std::fs::read(path) {
        Ok(bytes) => bytes,
        Err(err) => {
            eprintln!("footprint: {path}: {err}");
            return ExitCode::FAILURE;
        }
    };
    let pool: Vec<String> = String::from_utf8_lossy(&original).lines().map(str::to_owned).collect();
    let mut rng = Lcg(7);
    let mut engine = Engine::default();
    let mut disk = Disk::default();
    if let Err(err) = engine.manage("sample", &original, None) {
        eprintln!("footprint: {path} cannot be managed: {err}");
        return ExitCode::FAILURE;
    }
    disk.write(engine.pending());
    println!("sample {path}: {} lines, {}", pool.len(), kib(original.len()));
    println!("plain file: {}", kib(original.len().div_ceil(BLOCK_SIZE) * BLOCK_SIZE));
    println!("{:>6} | {:>10} | {:>8} | {:>6}", "saves", "on disk", "blocks", "kept");
    println!("{:>6} | {:>10} | {:>8} | {:>6}", 0, kib(disk.bytes()), disk.bytes().div_ceil(BLOCK_SIZE), 1);
    let checkpoints = [10, 20, 50, 100, 200, 400, 800];
    for save in 1..=saves {
        let content = engine.file("sample").unwrap().content(None).unwrap();
        let total = content.split(|b| *b == b'\n').count().saturating_sub(1).max(1);
        let start = rng.below(total) + 1;
        let span = rng.pick(&[1, 1, 2, 3, 5, 8, 12]);
        let inserts = rng.pick(&[0, 0, 0, 1, 2, 4]);
        let deletes = rng.pick(&[0, 0, 0, 1, 2]);
        let delete = (span + deletes).min(total + 1 - start);
        let lines = (0..span + inserts).map(|_| pool[rng.below(pool.len())].clone().into_bytes()).collect();
        engine.edit("sample", &content, None, vec![Replace { start, delete, lines }], None).unwrap();
        disk.write(engine.pending());
        if checkpoints.contains(&save) || save == saves {
            let file = engine.file("sample").unwrap();
            let kept = file.history().filter(|v| !file.is_pruned(v.number)).count();
            println!(
                "{:>6} | {:>10} | {:>8} | {:>6}",
                save,
                kib(disk.bytes()),
                disk.bytes().div_ceil(BLOCK_SIZE),
                kept
            );
        }
    }
    ExitCode::SUCCESS
}
