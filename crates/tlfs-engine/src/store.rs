use std::collections::{HashMap, HashSet};
use std::sync::Arc;
use std::time::{Duration, UNIX_EPOCH};

use crate::history::{Conflict, Engine, LineId, ManagedFile, Origin, Version, VersionInfo, Writer};
use crate::merge::{Line, changes};
use crate::text::{BLOCK_HEADER, BLOCK_SIZE, DIR_ENTRY, Eol, RECORD_HEADER, RECORD_MAX, Shape};

const BLOCK_MAGIC: &[u8; 4] = b"TLFB";
const MORE: u16 = 0x8000;
const ENTRY_VERSION: u8 = 1;
const ENTRY_CONFLICT: u8 = 2;
const ENTRY_RESOLVED: u8 = 3;
const ENTRY_PRUNED_RUN: u8 = 4;
const BODY_CHECKPOINT: u8 = 0;
const BODY_DELTA: u8 = 1;

#[derive(Debug, PartialEq, Eq)]
pub struct StoreError(pub String);

impl std::error::Error for StoreError {}

impl std::fmt::Display for StoreError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.0)
    }
}

fn corrupt(what: &str) -> StoreError {
    StoreError(format!("damaged store: {what}"))
}

type Record = (LineId, Vec<u8>, bool);

#[derive(Clone)]
struct Block {
    index: u32,
    bytes: Box<[u8; BLOCK_SIZE]>,
    count: u16,
    data_start: usize,
}

impl Block {
    fn empty(index: u32) -> Block {
        let mut block = Block { index, bytes: Box::new([0; BLOCK_SIZE]), count: 0, data_start: BLOCK_SIZE };
        block.bytes[..4].copy_from_slice(BLOCK_MAGIC);
        block.bytes[4..8].copy_from_slice(&index.to_le_bytes());
        block
    }

    fn fits(&self, len: usize) -> bool {
        BLOCK_HEADER + DIR_ENTRY * (self.count as usize + 1) + RECORD_HEADER + len <= self.data_start
    }

    fn put(&mut self, id: LineId, part: &[u8], more: bool) {
        let size = RECORD_HEADER + part.len();
        self.data_start -= size;
        let at = self.data_start;
        self.bytes[at..at + 4].copy_from_slice(&id.0.to_le_bytes());
        let flags = part.len() as u16 | if more { MORE } else { 0 };
        self.bytes[at + 4..at + 6].copy_from_slice(&flags.to_le_bytes());
        self.bytes[at + 6..at + size].copy_from_slice(part);
        let dir = BLOCK_HEADER + DIR_ENTRY * self.count as usize;
        self.bytes[dir..dir + 2].copy_from_slice(&(at as u16).to_le_bytes());
        self.bytes[dir + 2..dir + 4].copy_from_slice(&(size as u16).to_le_bytes());
        self.count += 1;
        self.bytes[8..10].copy_from_slice(&self.count.to_le_bytes());
    }

    fn parse(index: u32, raw: &[u8]) -> Result<(Block, Vec<Record>), StoreError> {
        if raw.len() != BLOCK_SIZE || &raw[..4] != BLOCK_MAGIC {
            return Err(corrupt(&format!("block {index} has no header")));
        }
        let count = u16::from_le_bytes([raw[8], raw[9]]);
        let mut records = Vec::with_capacity(count as usize);
        let mut data_start = BLOCK_SIZE;
        for n in 0..count as usize {
            let dir = BLOCK_HEADER + DIR_ENTRY * n;
            let at = u16::from_le_bytes([raw[dir], raw[dir + 1]]) as usize;
            let size = u16::from_le_bytes([raw[dir + 2], raw[dir + 3]]) as usize;
            if at < BLOCK_HEADER || at + size > BLOCK_SIZE || size < RECORD_HEADER {
                return Err(corrupt(&format!("record {n} of block {index}")));
            }
            let id = LineId(u32::from_le_bytes(raw[at..at + 4].try_into().unwrap()));
            let flags = u16::from_le_bytes([raw[at + 4], raw[at + 5]]);
            records.push((id, raw[at + RECORD_HEADER..at + size].to_vec(), flags & MORE != 0));
            data_start = data_start.min(at);
        }
        let mut bytes = Box::new([0; BLOCK_SIZE]);
        bytes.copy_from_slice(raw);
        Ok((Block { index, bytes, count, data_start }, records))
    }
}

#[derive(Clone, Default)]
pub struct Sink {
    open: Option<Block>,
    lines_done: u32,
    versions_done: usize,
    conflicts_done: usize,
    resolved_done: HashSet<u64>,
    since_checkpoint: usize,
    rewrite: bool,
}

impl Sink {
    pub(crate) fn rewrite(&mut self) {
        *self = Sink { rewrite: true, ..Sink::default() };
    }
}

pub struct Flush {
    pub rewrite: bool,
    pub blocks: Vec<(u32, Box<[u8; BLOCK_SIZE]>)>,
    pub log: Vec<u8>,
}

struct Out(Vec<u8>);

impl Out {
    fn u8(&mut self, v: u8) {
        self.0.push(v);
    }
    fn u32(&mut self, v: u32) {
        self.0.extend_from_slice(&v.to_le_bytes());
    }
    fn u64(&mut self, v: u64) {
        self.0.extend_from_slice(&v.to_le_bytes());
    }
    fn bytes(&mut self, v: &[u8]) {
        self.u32(v.len() as u32);
        self.0.extend_from_slice(v);
    }
    fn ids(&mut self, ids: &[LineId]) {
        self.u32(ids.len() as u32);
        ids.iter().for_each(|id| self.u32(id.0));
    }
    fn writer(&mut self, writer: &Option<Writer>) {
        match writer {
            None => self.u8(0),
            Some(w) => {
                self.u8(1);
                self.u32(w.uid);
                self.u32(w.pid);
                self.bytes(w.program.as_bytes());
                match &w.agent {
                    None => self.u8(0),
                    Some(agent) => {
                        self.u8(1);
                        self.bytes(agent.as_bytes());
                    }
                }
            }
        }
    }
    fn texts(&mut self, texts: &[Vec<u8>]) {
        self.u32(texts.len() as u32);
        texts.iter().for_each(|t| self.bytes(t));
    }
    fn entry(&mut self, kind: u8, payload: Out) {
        self.u8(kind);
        self.u32(payload.0.len() as u32);
        self.0.extend_from_slice(&payload.0);
    }
}

struct In<'a>(&'a [u8]);

impl<'a> In<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8], StoreError> {
        if self.0.len() < n {
            return Err(corrupt("log entry ends early"));
        }
        let (head, tail) = self.0.split_at(n);
        self.0 = tail;
        Ok(head)
    }
    fn u8(&mut self) -> Result<u8, StoreError> {
        Ok(self.take(1)?[0])
    }
    fn u32(&mut self) -> Result<u32, StoreError> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }
    fn u64(&mut self) -> Result<u64, StoreError> {
        Ok(u64::from_le_bytes(self.take(8)?.try_into().unwrap()))
    }
    fn bytes(&mut self) -> Result<Vec<u8>, StoreError> {
        let len = self.u32()? as usize;
        Ok(self.take(len)?.to_vec())
    }
    fn string(&mut self) -> Result<String, StoreError> {
        String::from_utf8(self.bytes()?).map_err(|_| corrupt("text is not UTF-8"))
    }
    fn ids(&mut self) -> Result<Vec<LineId>, StoreError> {
        (0..self.u32()?).map(|_| self.u32().map(LineId)).collect()
    }
    fn writer(&mut self) -> Result<Option<Writer>, StoreError> {
        if self.u8()? == 0 {
            return Ok(None);
        }
        let (uid, pid, program) = (self.u32()?, self.u32()?, self.string()?);
        let agent = if self.u8()? == 1 { Some(self.string()?) } else { None };
        Ok(Some(Writer { uid, pid, program, agent }))
    }
    fn texts(&mut self) -> Result<Vec<Vec<u8>>, StoreError> {
        (0..self.u32()?).map(|_| self.bytes()).collect()
    }
}

fn origin_code(origin: Origin) -> u8 {
    match origin {
        Origin::Activation => 0,
        Origin::Edit => 1,
        Origin::External => 2,
        Origin::Resolution => 3,
        Origin::Restore => 4,
    }
}

fn origin_of(code: u8) -> Result<Origin, StoreError> {
    Ok(match code {
        0 => Origin::Activation,
        1 => Origin::Edit,
        2 => Origin::External,
        3 => Origin::Resolution,
        4 => Origin::Restore,
        _ => return Err(corrupt("unknown version origin")),
    })
}

fn conflict_entry(c: &Conflict) -> Out {
    let mut p = Out(Vec::new());
    p.u64(c.id);
    p.u64(c.base);
    p.u64(c.against);
    p.u32(c.start as u32);
    p.u32(c.delete as u32);
    p.texts(&c.ours);
    p.texts(&c.theirs);
    p.writer(&c.writer);
    p
}

impl ManagedFile {
    pub fn unflushed_bytes(&self) -> usize {
        let lines: usize = (self.sink.lines_done..self.next_id)
            .filter_map(|id| self.texts.get(&LineId(id)))
            .map(|t| t.len() + RECORD_HEADER + DIR_ENTRY)
            .sum();
        lines + (self.versions.len() - self.sink.versions_done) * 64
    }

    pub fn pending(&mut self) -> Option<Flush> {
        let mut flush = Flush { rewrite: std::mem::take(&mut self.sink.rewrite), blocks: Vec::new(), log: Vec::new() };
        let new_lines = self.sink.lines_done..self.next_id;
        if !new_lines.is_empty() {
            let mut block = self.sink.open.take().unwrap_or_else(|| Block::empty(0));
            for raw in new_lines {
                let Some(text) = self.texts.get(&LineId(raw)) else { continue };
                let parts: Vec<&[u8]> = if text.is_empty() { vec![&[][..]] } else { text.chunks(RECORD_MAX).collect() };
                for (n, part) in parts.iter().enumerate() {
                    if !block.fits(part.len()) {
                        let next = Block::empty(block.index + 1);
                        flush.blocks.push((block.index, block.bytes.clone()));
                        block = next;
                    }
                    block.put(LineId(raw), part, n + 1 < parts.len());
                }
            }
            flush.blocks.push((block.index, block.bytes.clone()));
            self.sink.open = Some(block);
            self.sink.lines_done = self.next_id;
        }
        let mut log = Out(Vec::new());
        let mut number = self.sink.versions_done;
        while number < self.versions.len() {
            let version = &self.versions[number];
            if version.pruned {
                let run = self.versions[number..].iter().take_while(|v| v.pruned).count();
                let mut p = Out(Vec::new());
                p.u64(number as u64);
                p.u64(run as u64);
                log.entry(ENTRY_PRUNED_RUN, p);
                number += run;
                continue;
            }
            let mut p = Out(Vec::new());
            let since = version.info.time.duration_since(UNIX_EPOCH).unwrap_or_default();
            p.u64(version.info.number);
            p.u64(since.as_secs());
            p.u32(since.subsec_nanos());
            p.u8(origin_code(version.info.origin));
            p.u8(matches!(version.shape.eol, Eol::CrLf) as u8);
            p.u8(version.shape.final_newline as u8);
            p.writer(&version.info.writer);
            match version.info.group {
                None => p.u8(0),
                Some(group) => {
                    p.u8(1);
                    p.u64(group);
                }
            }
            let full = version.lines.len() * 4;
            let hunks = match number.checked_sub(1).map(|n| &self.versions[n]) {
                Some(previous) if !previous.pruned => Some(changes(&previous.lines, &version.lines)),
                _ => None,
            };
            let delta_size = hunks.as_ref().map(|h| h.iter().map(|h| 12 + 4 * h.lines.len()).sum::<usize>());
            match (hunks, delta_size) {
                (Some(hunks), Some(size)) if self.sink.since_checkpoint + size <= full => {
                    self.sink.since_checkpoint += size;
                    p.u8(BODY_DELTA);
                    p.u32(hunks.len() as u32);
                    for hunk in hunks {
                        p.u32(hunk.start as u32);
                        p.u32(hunk.end as u32);
                        let ids: Vec<LineId> = hunk
                            .lines
                            .iter()
                            .map(|l| if let Line::Kept(id) = l { *id } else { unreachable!() })
                            .collect();
                        p.ids(&ids);
                    }
                }
                _ => {
                    self.sink.since_checkpoint = 0;
                    p.u8(BODY_CHECKPOINT);
                    p.ids(&version.lines);
                }
            }
            log.entry(ENTRY_VERSION, p);
            number += 1;
        }
        self.sink.versions_done = self.versions.len();
        for conflict in &self.conflicts[self.sink.conflicts_done..] {
            log.entry(ENTRY_CONFLICT, conflict_entry(conflict));
        }
        self.sink.conflicts_done = self.conflicts.len();
        for conflict in self.conflicts.iter().filter(|c| c.resolved) {
            if self.sink.resolved_done.insert(conflict.id) {
                let mut p = Out(Vec::new());
                p.u64(conflict.id);
                log.entry(ENTRY_RESOLVED, p);
            }
        }
        flush.log = log.0;
        (!flush.blocks.is_empty() || !flush.log.is_empty()).then_some(flush)
    }

    pub fn load(blocks: &[u8], log: &[u8]) -> Result<ManagedFile, StoreError> {
        let mut texts: HashMap<LineId, Vec<u8>> = HashMap::new();
        let mut open = None;
        let mut next_id = 0;
        for (index, raw) in blocks.chunks(BLOCK_SIZE).enumerate() {
            let (block, records) = Block::parse(index as u32, raw)?;
            for (id, part, _) in records {
                texts.entry(id).or_default().extend_from_slice(&part);
                next_id = next_id.max(id.0 + 1);
            }
            open = Some(block);
        }
        let mut file =
            ManagedFile { texts, versions: Vec::new(), conflicts: Vec::new(), next_id, sink: Sink::default() };
        let mut reader = In(log);
        while !reader.0.is_empty() {
            let Ok(kind) = reader.u8() else { break };
            let Ok(len) = reader.u32() else { break };
            let Ok(payload) = reader.take(len as usize) else { break };
            file.replay(kind, &mut In(payload))?;
        }
        if file.versions.is_empty() {
            return Err(corrupt("no versions"));
        }
        let resolved = file.conflicts.iter().filter(|c| c.resolved).map(|c| c.id).collect();
        file.sink = Sink {
            open,
            lines_done: file.next_id,
            versions_done: file.versions.len(),
            conflicts_done: file.conflicts.len(),
            resolved_done: resolved,
            since_checkpoint: 0,
            rewrite: false,
        };
        Ok(file)
    }

    fn replay(&mut self, kind: u8, p: &mut In<'_>) -> Result<(), StoreError> {
        match kind {
            ENTRY_VERSION => {
                let number = p.u64()?;
                let time = UNIX_EPOCH + Duration::from_secs(p.u64()?) + Duration::from_nanos(p.u32()? as u64);
                let origin = origin_of(p.u8()?)?;
                let eol = if p.u8()? == 1 { Eol::CrLf } else { Eol::Lf };
                let final_newline = p.u8()? == 1;
                let writer = p.writer()?;
                let group = if p.u8()? == 1 { Some(p.u64()?) } else { None };
                let lines = match p.u8()? {
                    BODY_CHECKPOINT => p.ids()?,
                    BODY_DELTA => {
                        let previous = self.versions.last().ok_or_else(|| corrupt("delta before any version"))?;
                        let mut lines = Vec::new();
                        let mut at = 0;
                        for _ in 0..p.u32()? {
                            let (start, end) = (p.u32()? as usize, p.u32()? as usize);
                            if start < at || end > previous.lines.len() {
                                return Err(corrupt("delta out of range"));
                            }
                            lines.extend_from_slice(&previous.lines[at..start]);
                            lines.extend(p.ids()?);
                            at = end;
                        }
                        lines.extend_from_slice(&previous.lines[at..]);
                        lines
                    }
                    _ => return Err(corrupt("unknown version body")),
                };
                if number != self.versions.len() as u64 || lines.iter().any(|id| !self.texts.contains_key(id)) {
                    return Err(corrupt(&format!("version {number}")));
                }
                let info = VersionInfo { number, time, origin, writer, group };
                let shape = Shape { eol, final_newline };
                let previous = self.versions.iter().rev().find(|v| !v.pruned).map(|v| v.lines.as_slice());
                let cost = crate::budget::log_cost(previous, &lines);
                self.versions.push(Version { info, lines: Arc::new(lines), shape, pruned: false, cost });
            }
            ENTRY_CONFLICT => {
                let conflict = Conflict {
                    id: p.u64()?,
                    base: p.u64()?,
                    against: p.u64()?,
                    start: p.u32()? as usize,
                    delete: p.u32()? as usize,
                    ours: p.texts()?,
                    theirs: p.texts()?,
                    writer: p.writer()?,
                    resolved: false,
                };
                self.conflicts.push(conflict);
            }
            ENTRY_PRUNED_RUN => {
                let (first, count) = (p.u64()?, p.u64()?);
                if first != self.versions.len() as u64 {
                    return Err(corrupt("cleared versions out of order"));
                }
                for number in first..first + count {
                    self.versions.push(Version::cleared(number));
                }
            }
            ENTRY_RESOLVED => {
                let id = p.u64()?;
                if let Some(conflict) = self.conflicts.iter_mut().find(|c| c.id == id) {
                    conflict.resolved = true;
                }
            }
            _ => return Err(corrupt("unknown log entry")),
        }
        Ok(())
    }
}

pub struct EngineFlush {
    pub index: Vec<u8>,
    pub files: Vec<(u64, Flush)>,
    pub released: Vec<u64>,
    pub snapshots: Vec<u8>,
}

impl Engine {
    pub fn unflushed_bytes(&self) -> usize {
        self.files.values().map(ManagedFile::unflushed_bytes).sum()
    }

    pub fn pending(&mut self) -> EngineFlush {
        let mut index = Vec::new();
        for (key, path) in &self.keys[self.keys_done..] {
            index.extend_from_slice(format!("{key}\t{path}\n").as_bytes());
        }
        self.keys_done = self.keys.len();
        let released = std::mem::take(&mut self.released);
        for key in &released {
            index.extend_from_slice(format!("-{key}\n").as_bytes());
        }
        let mut files = Vec::new();
        for (key, path) in &self.keys {
            if let Some(flush) = self.files.get_mut(path).and_then(ManagedFile::pending) {
                files.push((*key, flush));
            }
        }
        let snapshots = std::mem::take(&mut self.snapshot_log);
        EngineFlush { index, files, released, snapshots }
    }

    pub fn load(
        index: &str,
        snapshots: &str,
        mut read: impl FnMut(u64) -> Result<(Vec<u8>, Vec<u8>), StoreError>,
    ) -> Result<Engine, StoreError> {
        let mut engine = Engine::default();
        let mut live: Vec<(u64, &str)> = Vec::new();
        for line in index.lines().filter(|line| !line.is_empty()) {
            if let Some(gone) = line.strip_prefix('-') {
                let gone: u64 = gone.parse().map_err(|_| corrupt("index key"))?;
                live.retain(|(key, _)| *key != gone);
                engine.highest_key = engine.highest_key.max(gone);
                continue;
            }
            let (key, path) = line.split_once('\t').ok_or_else(|| corrupt("index line"))?;
            let key: u64 = key.parse().map_err(|_| corrupt("index key"))?;
            engine.highest_key = engine.highest_key.max(key);
            live.push((key, path));
        }
        for (key, path) in live {
            let (blocks, log) = read(key)?;
            let file = ManagedFile::load(&blocks, &log)?;
            engine.last_conflict = engine.last_conflict.max(file.conflicts.iter().map(|c| c.id).max().unwrap_or(0));
            engine.last_group =
                engine.last_group.max(file.versions.iter().filter_map(|v| v.info.group).max().unwrap_or(0));
            engine.files.insert(path.to_owned(), file);
            engine.keys.push((key, path.to_owned()));
        }
        engine.keys_done = engine.keys.len();
        engine.load_snapshots(snapshots)?;
        Ok(engine)
    }
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;

    use super::*;
    use crate::{Replace, Take};

    #[derive(Default)]
    struct Disk {
        index: Vec<u8>,
        blocks: HashMap<u64, Vec<u8>>,
        logs: HashMap<u64, Vec<u8>>,
    }

    impl Disk {
        fn write(&mut self, flush: EngineFlush) {
            self.index.extend(flush.index);
            for (key, file) in flush.files {
                let blocks = self.blocks.entry(key).or_default();
                for (n, bytes) in file.blocks {
                    let at = n as usize * BLOCK_SIZE;
                    if blocks.len() < at + BLOCK_SIZE {
                        blocks.resize(at + BLOCK_SIZE, 0);
                    }
                    blocks[at..at + BLOCK_SIZE].copy_from_slice(&bytes[..]);
                }
                self.logs.entry(key).or_default().extend(file.log);
            }
        }

        fn load(&self) -> Engine {
            Engine::load(std::str::from_utf8(&self.index).unwrap(), "", |key| {
                Ok((self.blocks[&key].clone(), self.logs[&key].clone()))
            })
            .unwrap()
        }
    }

    fn replace(start: usize, delete: usize, lines: &[&str]) -> Replace {
        Replace { start, delete, lines: lines.iter().map(|l| l.as_bytes().to_vec()).collect() }
    }

    fn agent(name: &str) -> Option<Writer> {
        Some(Writer { uid: 7, pid: 9, program: "tool".into(), agent: Some(name.into()) })
    }

    fn all_versions(engine: &Engine, path: &str) -> Vec<Vec<u8>> {
        let file = engine.file(path).unwrap();
        (0..=file.current_number()).map(|n| file.content(Some(n)).unwrap()).collect()
    }

    #[test]
    fn history_survives_a_round_trip_through_bytes() {
        let mut engine = Engine::default();
        let mut disk = Disk::default();
        let mut text = b"a\r\nb\r\nc".to_vec();
        engine.edit("x.txt", &text, None, vec![replace(1, 1, &["A"])], agent("one")).unwrap();
        disk.write(engine.pending());
        for n in 0..300 {
            let line = format!("line {n} {}", "z".repeat(n % 700));
            text = engine
                .edit(
                    "x.txt",
                    &engine.file("x.txt").unwrap().content(None).unwrap(),
                    None,
                    vec![replace(2, 0, &[&line])],
                    agent("two"),
                )
                .unwrap()
                .content;
            if n % 37 == 0 {
                disk.write(engine.pending());
            }
        }
        engine.edit("y.txt", b"1\n", None, vec![replace(1, 1, &["one"])], None).unwrap();
        let clash = engine.edit("y.txt", b"one\n", Some(0), vec![replace(1, 1, &["two"])], agent("b")).unwrap();
        let settled = clash.conflicts[0].id;
        engine.edit("y.txt", b"one\n", Some(0), vec![replace(1, 1, &["three"])], agent("c")).unwrap();
        engine.resolve("y.txt", b"one\n", settled, Take::Theirs, None).unwrap();
        disk.write(engine.pending());
        assert!(engine.pending().files.is_empty());

        let loaded = disk.load();
        assert_eq!(all_versions(&loaded, "x.txt"), all_versions(&engine, "x.txt"));
        assert_eq!(loaded.file("x.txt").unwrap().content(None).unwrap(), text);
        let history: Vec<_> =
            loaded.file("x.txt").unwrap().history().map(|v| (v.number, v.origin, v.writer.clone())).collect();
        let expected: Vec<_> =
            engine.file("x.txt").unwrap().history().map(|v| (v.number, v.origin, v.writer.clone())).collect();
        assert_eq!(history, expected);
        let conflicts: Vec<_> = loaded.file("y.txt").unwrap().conflicts().cloned().collect();
        let expected: Vec<_> = engine.file("y.txt").unwrap().conflicts().cloned().collect();
        assert_eq!(conflicts, expected);
        assert_eq!(loaded.last_conflict, engine.last_conflict);
    }

    #[test]
    fn a_loaded_engine_keeps_appending_where_it_stopped() {
        let mut engine = Engine::default();
        let mut disk = Disk::default();
        engine.edit("f", b"a\n", None, vec![replace(2, 0, &["b"])], None).unwrap();
        disk.write(engine.pending());
        let mut reloaded = disk.load();
        reloaded.edit("f", b"a\nb\n", None, vec![replace(3, 0, &["c"])], None).unwrap();
        disk.write(reloaded.pending());
        let again = disk.load();
        assert_eq!(again.file("f").unwrap().content(None).unwrap(), b"a\nb\nc\n");
        assert_eq!(again.file("f").unwrap().current_number(), 2);
    }

    #[test]
    fn released_files_stay_released_after_a_reload() {
        let mut engine = Engine::default();
        let mut disk = Disk::default();
        engine.edit("f", b"a\n", None, vec![replace(2, 0, &["b"])], None).unwrap();
        engine.edit("g", b"a\n", None, vec![replace(2, 0, &["b"])], None).unwrap();
        disk.write(engine.pending());
        assert!(engine.unmanage("f"));
        let flush = engine.pending();
        assert_eq!(flush.released, vec![1]);
        disk.write(flush);
        let mut loaded = disk.load();
        assert!(loaded.file("f").is_none() && loaded.file("g").is_some());
        loaded.edit("f", b"a\n", None, vec![replace(2, 0, &["c"])], None).unwrap();
        assert_eq!(loaded.pending().index, b"3\tf\n");
    }

    #[test]
    fn change_groups_survive_a_reload() {
        let mut engine = Engine::default();
        let mut disk = Disk::default();
        let edit = |path: &str| crate::FileEdit {
            path: path.into(),
            on_disk: b"a\n".to_vec(),
            base: None,
            replaces: vec![replace(1, 1, &["b"])],
        };
        let group = engine.edit_many(vec![edit("x"), edit("y")], None).unwrap().group;
        disk.write(engine.pending());
        let mut loaded = disk.load();
        assert_eq!(loaded.file("x").unwrap().history().last().unwrap().group, group);
        assert_eq!(loaded.group_members(group.unwrap()), ["x", "y"]);
        let next = loaded.edit_many(vec![edit("z"), edit("w")], None).unwrap().group;
        assert_eq!(next, group.map(|g| g + 1));
    }

    #[test]
    fn a_trimmed_file_is_rewritten_and_reloads_the_same() {
        let mut engine = Engine::default();
        let mut disk = Disk::default();
        let start: String = (0..200).map(|n| format!("line {n}\n")).collect();
        engine.edit("f", start.as_bytes(), None, vec![replace(1, 1, &["first"])], None).unwrap();
        disk.write(engine.pending());
        for n in 0..120 {
            let on_disk = engine.file("f").unwrap().content(None).unwrap();
            let line = format!("{n} {}", "z".repeat(2000));
            engine.edit("f", &on_disk, None, vec![replace(1, 1, &[&line])], None).unwrap();
        }
        let flush = engine.pending();
        assert!(flush.files[0].1.rewrite);
        disk.blocks.clear();
        disk.logs.clear();
        disk.write(flush);
        let loaded = disk.load();
        let (a, b) = (engine.file("f").unwrap(), loaded.file("f").unwrap());
        assert_eq!(a.content(None).unwrap(), b.content(None).unwrap());
        let flags = |f: &ManagedFile| f.versions.iter().map(|v| v.pruned).collect::<Vec<_>>();
        assert_eq!(flags(a), flags(b));
        assert!(flags(b)[0]);
    }

    #[test]
    fn a_torn_log_tail_is_ignored() {
        let mut engine = Engine::default();
        let mut disk = Disk::default();
        engine.edit("f", b"a\n", None, vec![replace(2, 0, &["b"])], None).unwrap();
        disk.write(engine.pending());
        engine.edit("f", b"a\nb\n", None, vec![replace(3, 0, &["c"])], None).unwrap();
        disk.write(engine.pending());
        let log = disk.logs.get_mut(&1).unwrap();
        log.truncate(log.len() - 3);
        assert_eq!(disk.load().file("f").unwrap().current_number(), 1);
    }

    #[test]
    fn deltas_stay_small_until_a_checkpoint_pays_off() {
        let mut engine = Engine::default();
        let start: Vec<u8> = (0..800).flat_map(|n| format!("line {n}\n").into_bytes()).collect();
        engine.edit("f", &start, None, vec![replace(1, 1, &["first"])], None).unwrap();
        let first = engine.pending().files[0].1.log.len();
        let content = engine.file("f").unwrap().content(None).unwrap();
        engine.edit("f", &content, None, vec![replace(400, 1, &["middle"])], None).unwrap();
        let second = engine.pending().files[0].1.log.len();
        assert!(first > 3200, "{first}");
        assert!(second < 120, "{second}");
    }
}
