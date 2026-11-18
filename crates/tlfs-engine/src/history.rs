use std::collections::{BTreeMap, HashMap};
use std::sync::Arc;
use std::time::SystemTime;

use crate::merge::{Hunk, Line, changes, merge};
use crate::snapshot::Snapshot;
use crate::store::Sink;
use crate::text::{self, Rejection, Shape};

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct LineId(pub(crate) u32);

impl LineId {
    #[cfg(test)]
    pub(crate) fn new(raw: u32) -> LineId {
        LineId(raw)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Writer {
    pub uid: u32,
    pub pid: u32,
    pub program: String,
    pub agent: Option<String>,
}

impl Writer {
    pub fn same_as(&self, other: &Writer) -> bool {
        match (&self.agent, &other.agent) {
            (Some(a), Some(b)) => a == b,
            (None, None) => self.uid == other.uid && self.program == other.program,
            _ => false,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Origin {
    Activation,
    Edit,
    External,
    Resolution,
    Restore,
}

#[derive(Clone, Debug)]
pub struct VersionInfo {
    pub number: u64,
    pub time: SystemTime,
    pub origin: Origin,
    pub writer: Option<Writer>,
    pub group: Option<u64>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Replace {
    pub start: usize,
    pub delete: usize,
    pub lines: Vec<Vec<u8>>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum EditError {
    NotManaged,
    UnknownVersion(u64),
    UnknownConflict(u64),
    Pruned(u64),
    NeedsConfirmation(String),
    UnknownGroup(u64),
    DuplicateFile(String),
    UnknownSnapshot(String),
    SnapshotExists(String),
    BadSnapshotName,
    NoVersionAt,
    Overlap { index: usize },
    OutOfRange { index: usize, lines: usize },
    Rejected(Rejection),
}

impl std::fmt::Display for EditError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            EditError::NotManaged => write!(f, "the file is not under line management"),
            EditError::UnknownVersion(v) => write!(f, "version {v} does not exist"),
            EditError::UnknownConflict(id) => write!(f, "no unresolved conflict {id}"),
            EditError::Pruned(v) => write!(f, "version {v} was cleared to stay within the space budget"),
            EditError::NeedsConfirmation(why) => write!(f, "{why}; confirm to go ahead"),
            EditError::UnknownGroup(id) => write!(f, "no change group {id}"),
            EditError::DuplicateFile(path) => write!(f, "{path} appears twice in one request"),
            EditError::UnknownSnapshot(name) => write!(f, "no snapshot named {name}"),
            EditError::SnapshotExists(name) => write!(f, "a snapshot named {name} already exists"),
            EditError::BadSnapshotName => {
                write!(f, "snapshot names are 1 to 64 characters without tabs or line breaks")
            }
            EditError::NoVersionAt => write!(f, "the file has no version at that time"),
            EditError::Overlap { index } => write!(f, "replacement {index} overlaps or precedes the one before it"),
            EditError::OutOfRange { index, lines } => {
                write!(f, "replacement {index} reaches past the end of the base version ({lines} lines)")
            }
            EditError::Rejected(rejection) => write!(f, "{rejection}"),
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Take {
    Ours,
    Theirs,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Conflict {
    pub id: u64,
    pub base: u64,
    pub against: u64,
    pub start: usize,
    pub delete: usize,
    pub ours: Vec<Vec<u8>>,
    pub theirs: Vec<Vec<u8>>,
    pub writer: Option<Writer>,
    pub resolved: bool,
}

struct Outcome {
    version: Option<u64>,
    conflicts: Vec<Conflict>,
    resolved: Vec<Conflict>,
    same_gap_inserts: usize,
}

#[derive(Clone)]
pub(crate) struct Version {
    pub(crate) info: VersionInfo,
    pub(crate) lines: Arc<Vec<LineId>>,
    pub(crate) shape: Shape,
    pub(crate) pruned: bool,
    pub(crate) cost: usize,
}

impl Version {
    pub(crate) fn cleared(number: u64) -> Version {
        Version {
            info: VersionInfo { number, time: std::time::UNIX_EPOCH, origin: Origin::Edit, writer: None, group: None },
            lines: Arc::new(Vec::new()),
            shape: Shape { eol: crate::text::Eol::Lf, final_newline: true },
            pruned: true,
            cost: 0,
        }
    }
}

#[derive(Clone)]
pub struct ManagedFile {
    pub(crate) texts: HashMap<LineId, Vec<u8>>,
    pub(crate) versions: Vec<Version>,
    pub(crate) conflicts: Vec<Conflict>,
    pub(crate) next_id: u32,
    pub(crate) sink: Sink,
}

impl ManagedFile {
    pub(crate) fn new(lines: Vec<Vec<u8>>, shape: Shape, writer: Option<Writer>) -> Self {
        let mut file = ManagedFile {
            texts: HashMap::new(),
            versions: Vec::new(),
            conflicts: Vec::new(),
            next_id: 0,
            sink: Sink::default(),
        };
        let ids = lines.into_iter().map(|text| file.store(text)).collect();
        file.push(ids, shape, Origin::Activation, writer);
        file
    }

    fn store(&mut self, text: Vec<u8>) -> LineId {
        let id = LineId(self.next_id);
        self.next_id += 1;
        self.texts.insert(id, text);
        id
    }

    pub(crate) fn push(&mut self, lines: Vec<LineId>, shape: Shape, origin: Origin, writer: Option<Writer>) -> u64 {
        let number = self.versions.len() as u64;
        let info = VersionInfo { number, time: SystemTime::now(), origin, writer, group: None };
        let cost =
            crate::budget::log_cost(self.versions.iter().rev().find(|v| !v.pruned).map(|v| v.lines.as_slice()), &lines);
        self.versions.push(Version { info, lines: Arc::new(lines), shape, pruned: false, cost });
        number
    }

    pub(crate) fn current(&self) -> &Version {
        self.versions.last().expect("a managed file always has version 0")
    }

    pub(crate) fn version(&self, number: u64) -> Result<&Version, EditError> {
        match self.versions.get(number as usize) {
            Some(version) if version.pruned => Err(EditError::Pruned(number)),
            Some(version) => Ok(version),
            None => Err(EditError::UnknownVersion(number)),
        }
    }

    fn render(&self, version: &Version) -> Vec<u8> {
        text::render(version.lines.iter().map(|id| self.texts[id].as_slice()), version.shape)
    }

    pub fn current_number(&self) -> u64 {
        self.current().info.number
    }

    pub fn content(&self, number: Option<u64>) -> Result<Vec<u8>, EditError> {
        let version = match number {
            Some(number) => self.version(number)?,
            None => self.current(),
        };
        Ok(self.render(version))
    }

    pub fn history(&self) -> impl Iterator<Item = &VersionInfo> {
        self.versions.iter().map(|version| &version.info)
    }

    fn hunks(&self, base: &[LineId], edits: Vec<Replace>) -> Result<Vec<Hunk>, EditError> {
        let mut cursor = 0;
        let mut hunks = Vec::with_capacity(edits.len());
        for (index, edit) in edits.into_iter().enumerate() {
            let begin = edit.start.saturating_sub(1);
            if edit.start == 0 || begin < cursor {
                return Err(EditError::Overlap { index });
            }
            if begin + edit.delete > base.len() {
                return Err(EditError::OutOfRange { index, lines: base.len() });
            }
            cursor = begin + edit.delete;
            hunks.push(Hunk { start: begin, end: cursor, lines: edit.lines.into_iter().map(Line::New).collect() });
        }
        Ok(hunks)
    }

    fn text_of(&self, line: &Line) -> Vec<u8> {
        match line {
            Line::Kept(id) => self.texts[id].clone(),
            Line::New(bytes) => bytes.clone(),
        }
    }

    fn commit(&mut self, lines: Vec<Line>, origin: Origin, writer: Option<Writer>) -> Result<u64, EditError> {
        let texts: Vec<Vec<u8>> = lines.iter().map(|line| self.text_of(line)).collect();
        text::check(&texts).map_err(EditError::Rejected)?;
        let ids = lines
            .into_iter()
            .map(|line| match line {
                Line::Kept(id) => id,
                Line::New(bytes) => self.store(bytes),
            })
            .collect();
        let shape = self.current().shape;
        Ok(self.push(ids, shape, origin, writer))
    }

    fn replace(
        &mut self,
        base: u64,
        edits: Vec<Replace>,
        writer: Option<Writer>,
        next_conflict: &mut u64,
    ) -> Result<Outcome, EditError> {
        let base_lines = Arc::clone(&self.version(base)?.lines);
        let current = self.current_number();
        let ours = self.hunks(&base_lines, edits)?;
        let theirs = if base == current { Vec::new() } else { changes(&base_lines, &self.current().lines) };
        let merged = merge(&base_lines, &theirs, &ours, |id| self.texts[&id].clone());
        let version =
            if merged.applied > 0 { Some(self.commit(merged.lines, Origin::Edit, writer.clone())?) } else { None };
        let mut resolved = Vec::new();
        if base == current
            && let Some(writer) = &writer
        {
            for conflict in self
                .conflicts
                .iter_mut()
                .filter(|c| !c.resolved && c.writer.as_ref().is_some_and(|w| w.same_as(writer)))
            {
                conflict.resolved = true;
                resolved.push(conflict.clone());
            }
        }
        let mut conflicts = Vec::new();
        for clash in merged.clashes {
            let hunk = &ours[clash.ours];
            *next_conflict += 1;
            let conflict = Conflict {
                id: *next_conflict,
                base,
                against: current,
                start: hunk.start + 1,
                delete: hunk.end - hunk.start,
                ours: hunk.lines.iter().map(|line| self.text_of(line)).collect(),
                theirs: clash
                    .theirs
                    .iter()
                    .flat_map(|&t| theirs[t].lines.iter().map(|line| self.text_of(line)))
                    .collect(),
                writer: writer.clone(),
                resolved: false,
            };
            self.conflicts.push(conflict.clone());
            conflicts.push(conflict);
        }
        Ok(Outcome { version, conflicts, resolved, same_gap_inserts: merged.same_gap_inserts.len() })
    }

    pub fn conflicts(&self) -> impl Iterator<Item = &Conflict> {
        self.conflicts.iter()
    }

    fn resolve(&mut self, id: u64, take: Take, writer: Option<Writer>) -> Result<(Option<u64>, Conflict), EditError> {
        let index =
            self.conflicts.iter().position(|c| c.id == id && !c.resolved).ok_or(EditError::UnknownConflict(id))?;
        let conflict = self.conflicts[index].clone();
        let version = match take {
            Take::Theirs => None,
            Take::Ours => {
                let base_lines = Arc::clone(&self.version(conflict.base)?.lines);
                let ours = Hunk {
                    start: conflict.start - 1,
                    end: conflict.start - 1 + conflict.delete,
                    lines: conflict.ours.iter().cloned().map(Line::New).collect(),
                };
                let theirs: Vec<Hunk> =
                    changes(&base_lines, &self.current().lines).into_iter().filter(|t| !ours.overlaps(t)).collect();
                let merged = merge(&base_lines, &theirs, std::slice::from_ref(&ours), |id| self.texts[&id].clone());
                Some(self.commit(merged.lines, Origin::Resolution, writer)?)
            }
        };
        self.conflicts[index].resolved = true;
        Ok((version, self.conflicts[index].clone()))
    }

    pub(crate) fn observe(&mut self, bytes: &[u8], writer: Option<Writer>) -> Result<Option<u64>, Rejection> {
        if self.render(self.current()) == bytes {
            return Ok(None);
        }
        let (lines, shape) = text::split(bytes)?;
        let old = Arc::clone(&self.current().lines);
        let old_texts: Vec<&[u8]> = old.iter().map(|id| self.texts[id].as_slice()).collect();
        let new_texts: Vec<&[u8]> = lines.iter().map(Vec::as_slice).collect();
        let mut kept: Vec<Option<LineId>> = vec![None; lines.len()];
        for op in similar::capture_diff_slices(similar::Algorithm::Myers, &old_texts, &new_texts) {
            if let similar::DiffOp::Equal { old_index, new_index, len } = op {
                for offset in 0..len {
                    kept[new_index + offset] = Some(old[old_index + offset]);
                }
            }
        }
        let ids = kept.into_iter().zip(lines).map(|(id, text)| id.unwrap_or_else(|| self.store(text))).collect();
        Ok(Some(self.push(ids, shape, Origin::External, writer)))
    }
}

#[derive(Default)]
pub struct Engine {
    pub(crate) files: HashMap<String, ManagedFile>,
    pub(crate) last_conflict: u64,
    pub(crate) last_group: u64,
    pub(crate) keys: Vec<(u64, String)>,
    pub(crate) keys_done: usize,
    pub(crate) released: Vec<u64>,
    pub(crate) highest_key: u64,
    pub(crate) snapshots: BTreeMap<String, Snapshot>,
    pub(crate) snapshot_log: Vec<u8>,
}

#[derive(Debug, PartialEq, Eq)]
pub enum Observed {
    NotManaged,
    Unchanged,
    Recorded(u64),
    Released(Rejection),
}

pub struct Applied {
    pub version: u64,
    pub created: bool,
    pub content: Vec<u8>,
    pub conflicts: Vec<Conflict>,
    pub resolved: Vec<Conflict>,
    pub same_gap_inserts: usize,
}

impl Engine {
    pub fn file(&self, path: &str) -> Option<&ManagedFile> {
        self.files.get(path)
    }

    pub fn edit(
        &mut self,
        path: &str,
        on_disk: &[u8],
        base: Option<u64>,
        edits: Vec<Replace>,
        writer: Option<Writer>,
    ) -> Result<Applied, EditError> {
        let activating = !self.files.contains_key(path);
        let Engine { files, last_conflict, .. } = self;
        let file = match files.get_mut(path) {
            Some(file) => {
                file.observe(on_disk, None).map_err(EditError::Rejected)?;
                file
            }
            None => {
                let (lines, shape) = text::split(on_disk).map_err(EditError::Rejected)?;
                files.entry(path.to_owned()).or_insert(ManagedFile::new(lines, shape, writer.clone()))
            }
        };
        let base = base.unwrap_or_else(|| file.current_number());
        match file.replace(base, edits, writer, last_conflict) {
            Ok(outcome) => {
                let applied = Applied {
                    version: outcome.version.unwrap_or_else(|| file.current_number()),
                    created: outcome.version.is_some(),
                    content: file.content(None)?,
                    conflicts: outcome.conflicts,
                    resolved: outcome.resolved,
                    same_gap_inserts: outcome.same_gap_inserts,
                };
                if activating {
                    self.highest_key += 1;
                    let key = self.highest_key;
                    self.keys.push((key, path.to_owned()));
                }
                self.enforce_budget(path);
                Ok(applied)
            }
            Err(err) => {
                if activating {
                    files.remove(path);
                }
                Err(err)
            }
        }
    }

    pub fn observe(&mut self, path: &str, on_disk: &[u8], writer: Option<Writer>) -> Observed {
        let Some(file) = self.files.get_mut(path) else { return Observed::NotManaged };
        match file.observe(on_disk, writer) {
            Ok(Some(version)) => {
                self.enforce_budget(path);
                Observed::Recorded(version)
            }
            Ok(None) => Observed::Unchanged,
            Err(rejection) => {
                self.unmanage(path);
                Observed::Released(rejection)
            }
        }
    }

    pub fn unmanage(&mut self, path: &str) -> bool {
        if self.files.remove(path).is_none() {
            return false;
        }
        if let Some(at) = self.keys.iter().position(|(_, p)| p == path) {
            let (key, _) = self.keys.remove(at);
            if at < self.keys_done {
                self.keys_done -= 1;
                self.released.push(key);
            }
        }
        true
    }

    pub fn resolve(
        &mut self,
        path: &str,
        on_disk: &[u8],
        id: u64,
        take: Take,
        writer: Option<Writer>,
    ) -> Result<Applied, EditError> {
        let file = self.files.get_mut(path).ok_or(EditError::NotManaged)?;
        file.observe(on_disk, None).map_err(EditError::Rejected)?;
        let (version, settled) = file.resolve(id, take, writer)?;
        let applied = Applied {
            version: version.unwrap_or_else(|| file.current_number()),
            created: version.is_some(),
            content: file.content(None)?,
            conflicts: Vec::new(),
            resolved: vec![settled],
            same_gap_inserts: 0,
        };
        self.enforce_budget(path);
        Ok(applied)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn lines(items: &[&str]) -> Vec<Vec<u8>> {
        items.iter().map(|s| s.as_bytes().to_vec()).collect()
    }

    fn replace(start: usize, delete: usize, new: &[&str]) -> Replace {
        Replace { start, delete, lines: lines(new) }
    }

    #[test]
    fn first_edit_activates_with_version_zero() {
        let mut engine = Engine::default();
        let applied = engine.edit("a.txt", b"one\ntwo\nthree\n", None, vec![replace(2, 1, &["TWO"])], None).unwrap();
        assert_eq!(applied.version, 1);
        assert_eq!(applied.content, b"one\nTWO\nthree\n");
        let file = engine.file("a.txt").unwrap();
        assert_eq!(file.content(Some(0)).unwrap(), b"one\ntwo\nthree\n");
        let origins: Vec<Origin> = file.history().map(|v| v.origin).collect();
        assert_eq!(origins, vec![Origin::Activation, Origin::Edit]);
    }

    #[test]
    fn one_replace_covers_insert_delete_modify() {
        let mut engine = Engine::default();
        let edits =
            vec![replace(1, 0, &["zero"]), replace(2, 1, &[]), replace(3, 1, &["3a", "3b"]), replace(4, 0, &["end"])];
        let applied = engine.edit("f", b"1\n2\n3\n", None, edits, None).unwrap();
        assert_eq!(applied.content, b"zero\n1\n3a\n3b\nend\n");
    }

    #[test]
    fn edits_keep_crlf_and_missing_final_newline() {
        let mut engine = Engine::default();
        let applied = engine.edit("w", b"a\r\nb", None, vec![replace(3, 0, &["c"])], None).unwrap();
        assert_eq!(applied.content, b"a\r\nb\r\nc");
    }

    #[test]
    fn rejects_bad_requests() {
        let mut engine = Engine::default();
        engine.edit("f", b"1\n2\n", None, vec![replace(1, 1, &["x"])], None).unwrap();
        let overlap = engine.edit("f", b"x\n2\n", None, vec![replace(1, 2, &[]), replace(2, 0, &["z"])], None);
        assert_eq!(overlap.err(), Some(EditError::Overlap { index: 1 }));
        let range = engine.edit("f", b"x\n2\n", None, vec![replace(2, 2, &[])], None);
        assert_eq!(range.err(), Some(EditError::OutOfRange { index: 0, lines: 2 }));
        let newline = engine.edit("f", b"x\n2\n", None, vec![replace(1, 0, &["a\nb"])], None);
        assert_eq!(newline.err(), Some(EditError::Rejected(Rejection::LineBreakInLine { line: 1 })));
    }

    fn writer(agent: &str) -> Option<Writer> {
        Some(Writer { uid: 1000, pid: 1, program: "agent".into(), agent: Some(agent.into()) })
    }

    #[test]
    fn edits_from_the_same_base_merge() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\nb\nc\n", None, vec![replace(1, 1, &["A"])], writer("one")).unwrap();
        let second = engine.edit("f", b"A\nb\nc\n", Some(0), vec![replace(3, 1, &["C"])], writer("two")).unwrap();
        assert_eq!(second.content, b"A\nb\nC\n");
        assert!(second.created && second.conflicts.is_empty());
    }

    #[test]
    fn a_clash_is_held_back_and_recorded() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\nb\nc\n", None, vec![replace(2, 1, &["B1"])], writer("one")).unwrap();
        let edits = vec![replace(2, 1, &["B2"]), replace(3, 1, &["C2"])];
        let second = engine.edit("f", b"a\nB1\nc\n", Some(0), edits, writer("two")).unwrap();
        assert_eq!(second.content, b"a\nB1\nC2\n");
        let [conflict] = second.conflicts.as_slice() else { panic!("{:?}", second.conflicts) };
        assert_eq!((conflict.base, conflict.against, conflict.start, conflict.delete), (0, 1, 2, 1));
        assert_eq!(conflict.ours, vec![b"B2".to_vec()]);
        assert_eq!(conflict.theirs, vec![b"B1".to_vec()]);
        assert_eq!(engine.file("f").unwrap().conflicts().filter(|c| !c.resolved).count(), 1);
    }

    #[test]
    fn a_fully_clashing_edit_makes_no_version() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\n", None, vec![replace(1, 1, &["one"])], writer("one")).unwrap();
        let second = engine.edit("f", b"one\n", Some(0), vec![replace(1, 1, &["two"])], writer("two")).unwrap();
        assert!(!second.created);
        assert_eq!(second.version, 1);
        assert_eq!(second.conflicts.len(), 1);
    }

    #[test]
    fn saving_again_from_the_newest_version_resolves_the_writers_conflicts() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\n", None, vec![replace(1, 1, &["one"])], writer("one")).unwrap();
        engine.edit("f", b"one\n", Some(0), vec![replace(1, 1, &["two"])], writer("two")).unwrap();
        engine.edit("f", b"one\n", Some(1), vec![replace(2, 0, &["x"])], writer("three")).unwrap();
        assert_eq!(engine.file("f").unwrap().conflicts().filter(|c| !c.resolved).count(), 1);
        engine.edit("f", b"one\nx\n", Some(2), vec![replace(1, 1, &["one+two"])], writer("two")).unwrap();
        assert_eq!(engine.file("f").unwrap().conflicts().filter(|c| !c.resolved).count(), 0);
    }

    #[test]
    fn a_conflict_can_be_settled_either_way() {
        for (take, expected) in [(Take::Theirs, b"one\nb\n".to_vec()), (Take::Ours, b"two\nb\n".to_vec())] {
            let mut engine = Engine::default();
            engine.edit("f", b"a\nb\n", None, vec![replace(1, 1, &["one"])], writer("one")).unwrap();
            let clash = engine.edit("f", b"one\nb\n", Some(0), vec![replace(1, 1, &["two"])], writer("two")).unwrap();
            let id = clash.conflicts[0].id;
            let settled = engine.resolve("f", b"one\nb\n", id, take, writer("user")).unwrap();
            assert_eq!(settled.content, expected);
            assert_eq!(settled.created, take == Take::Ours);
            assert!(engine.resolve("f", &settled.content, id, take, None).is_err());
        }
    }

    #[test]
    fn a_failed_first_edit_leaves_the_file_unmanaged() {
        let mut engine = Engine::default();
        let result = engine.edit("f", b"1\n", None, vec![replace(5, 0, &["x"])], None);
        assert!(matches!(result, Err(EditError::OutOfRange { .. })));
        assert!(engine.file("f").is_none());
    }

    #[test]
    fn non_text_files_stay_unmanaged() {
        let mut engine = Engine::default();
        let result = engine.edit("bin", b"\0\x01", None, vec![], None);
        assert_eq!(result.err(), Some(EditError::Rejected(Rejection::HasNul)));
        assert!(engine.file("bin").is_none());
    }

    #[test]
    fn a_plain_write_keeps_the_ids_of_unchanged_lines() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\nb\nc\nd\n", None, vec![replace(1, 0, &["top"])], writer("one")).unwrap();
        let plain = Writer { uid: 1000, pid: 2, program: "sed".into(), agent: None };
        assert_eq!(engine.observe("f", b"top\na\nb\nC\nd\n", Some(plain.clone())), Observed::Recorded(2));
        assert_eq!(engine.observe("f", b"top\na\nb\nC\nd\n", Some(plain)), Observed::Unchanged);
        let merged =
            engine.edit("f", b"top\na\nb\nC\nd\n", Some(1), vec![replace(2, 1, &["A"])], writer("two")).unwrap();
        assert!(merged.conflicts.is_empty(), "{:?}", merged.conflicts);
        assert_eq!(merged.content, b"top\nA\nb\nC\nd\n");
        let history: Vec<_> = engine.file("f").unwrap().history().map(|v| v.origin).collect();
        assert_eq!(history, [Origin::Activation, Origin::Edit, Origin::External, Origin::Edit]);
    }

    #[test]
    fn a_plain_write_to_the_changed_line_still_clashes() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\nb\n", None, vec![replace(1, 0, &["top"])], writer("one")).unwrap();
        engine.observe("f", b"top\nA\nb\n", None);
        let clash = engine.edit("f", b"top\nA\nb\n", Some(1), vec![replace(2, 1, &["a2"])], writer("two")).unwrap();
        assert_eq!(clash.conflicts.len(), 1);
    }

    #[test]
    fn a_plain_write_that_breaks_the_limits_releases_the_file() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\n", None, vec![replace(1, 0, &["x"])], None).unwrap();
        assert_eq!(engine.observe("f", b"\0binary", None), Observed::Released(Rejection::HasNul));
        assert!(engine.file("f").is_none());
        assert_eq!(engine.observe("g", b"x\n", None), Observed::NotManaged);
    }

    #[test]
    fn outside_changes_become_a_version_before_the_edit() {
        let mut engine = Engine::default();
        engine.edit("f", b"a\n", None, vec![replace(2, 0, &["b"])], None).unwrap();
        let applied = engine.edit("f", b"a\nb\nc\n", Some(2), vec![replace(4, 0, &["d"])], None).unwrap();
        assert_eq!(applied.version, 3);
        assert_eq!(applied.content, b"a\nb\nc\nd\n");
        let origins: Vec<Origin> = engine.file("f").unwrap().history().map(|v| v.origin).collect();
        assert_eq!(origins, vec![Origin::Activation, Origin::Edit, Origin::External, Origin::Edit]);
    }
}
