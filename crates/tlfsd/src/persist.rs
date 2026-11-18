use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::os::unix::fs::FileExt;
use std::path::{Path, PathBuf};

use tlfs_engine::text::BLOCK_SIZE;
use tlfs_engine::{Engine, EngineFlush, StoreError};

pub struct Store {
    dir: PathBuf,
}

fn read_or_empty(path: &Path) -> io::Result<Vec<u8>> {
    match fs::read(path) {
        Ok(bytes) => Ok(bytes),
        Err(err) if err.kind() == io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(err) => Err(err),
    }
}

impl Store {
    pub fn new(dir: PathBuf) -> io::Result<Store> {
        fs::create_dir_all(&dir)?;
        Ok(Store { dir })
    }

    fn blocks_path(&self, key: u64) -> PathBuf {
        self.dir.join(format!("{key}.lines"))
    }

    fn log_path(&self, key: u64) -> PathBuf {
        self.dir.join(format!("{key}.log"))
    }

    fn index_path(&self) -> PathBuf {
        self.dir.join("index")
    }

    pub fn load(&self) -> io::Result<Engine> {
        let index = read_or_empty(&self.index_path())?;
        let index = String::from_utf8(index).map_err(|_| io::Error::other("store index is not UTF-8"))?;
        let snapshots = read_or_empty(&self.dir.join("snapshots"))?;
        let snapshots = String::from_utf8(snapshots).map_err(|_| io::Error::other("snapshot log is not UTF-8"))?;
        Engine::load(&index, &snapshots, |key| {
            let blocks = read_or_empty(&self.blocks_path(key)).map_err(|e| StoreError(e.to_string()))?;
            let log = read_or_empty(&self.log_path(key)).map_err(|e| StoreError(e.to_string()))?;
            Ok((blocks, log))
        })
        .map_err(io::Error::other)
    }

    fn append(path: &Path, bytes: &[u8]) -> io::Result<()> {
        let mut file = OpenOptions::new().create(true).append(true).open(path)?;
        file.write_all(bytes)?;
        file.sync_data()
    }

    fn rewrite(&self, key: u64, file: &tlfs_engine::Flush) -> io::Result<()> {
        let blocks_tmp = self.dir.join(format!("{key}.lines.new"));
        let log_tmp = self.dir.join(format!("{key}.log.new"));
        let blocks = OpenOptions::new().create(true).truncate(true).write(true).open(&blocks_tmp)?;
        for (index, bytes) in &file.blocks {
            blocks.write_all_at(&bytes[..], *index as u64 * BLOCK_SIZE as u64)?;
        }
        blocks.sync_data()?;
        let mut log = OpenOptions::new().create(true).truncate(true).write(true).open(&log_tmp)?;
        log.write_all(&file.log)?;
        log.sync_data()?;
        fs::rename(&blocks_tmp, self.blocks_path(key))?;
        fs::rename(&log_tmp, self.log_path(key))
    }

    pub fn write(&self, flush: EngineFlush) -> io::Result<()> {
        for (key, file) in flush.files.iter().filter(|(_, f)| f.rewrite) {
            self.rewrite(*key, file)?;
        }
        for (key, file) in flush.files.iter().filter(|(_, f)| !f.rewrite) {
            if !file.blocks.is_empty() {
                let blocks =
                    OpenOptions::new().create(true).truncate(false).write(true).open(self.blocks_path(*key))?;
                for (index, bytes) in &file.blocks {
                    blocks.write_all_at(&bytes[..], *index as u64 * BLOCK_SIZE as u64)?;
                }
                blocks.sync_data()?;
            }
        }
        if !flush.index.is_empty() {
            Store::append(&self.index_path(), &flush.index)?;
        }
        for (key, file) in flush.files.iter().filter(|(_, f)| !f.rewrite) {
            if !file.log.is_empty() {
                Store::append(&self.log_path(*key), &file.log)?;
            }
        }
        for key in &flush.released {
            for path in [self.blocks_path(*key), self.log_path(*key)] {
                match fs::remove_file(path) {
                    Err(err) if err.kind() != io::ErrorKind::NotFound => return Err(err),
                    _ => {}
                }
            }
        }
        if !flush.snapshots.is_empty() {
            Store::append(&self.dir.join("snapshots"), &flush.snapshots)?;
        }
        if !flush.files.is_empty() || !flush.index.is_empty() || !flush.snapshots.is_empty() {
            File::open(&self.dir)?.sync_all()?;
        }
        Ok(())
    }
}
