use std::collections::HashMap;
use std::sync::Arc;
use std::time::SystemTime;

use crate::text::{self, Rejection, Shape};

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct LineId(u32);

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Writer {
    pub uid: u32,
    pub pid: u32,
    pub program: String,
    pub agent: Option<String>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Origin {
    Activation,
    Edit,
    External,
}

#[derive(Clone, Debug)]
pub struct VersionInfo {
    pub number: u64,
    pub time: SystemTime,
    pub origin: Origin,
    pub writer: Option<Writer>,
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
    StaleBase { base: u64, current: u64 },
    Overlap { index: usize },
    OutOfRange { index: usize, lines: usize },
    Rejected(Rejection),
}

impl std::fmt::Display for EditError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            EditError::NotManaged => write!(f, "the file is not under line management"),
            EditError::UnknownVersion(v) => write!(f, "version {v} does not exist"),
            EditError::StaleBase { base, current } => {
                write!(f, "base version {base} is not the current version {current}")
            }
            EditError::Overlap { index } => write!(f, "replacement {index} overlaps or precedes the one before it"),
            EditError::OutOfRange { index, lines } => {
                write!(f, "replacement {index} reaches past the end of the base version ({lines} lines)")
            }
            EditError::Rejected(rejection) => write!(f, "{rejection}"),
        }
    }
}

struct Version {
    info: VersionInfo,
    lines: Arc<Vec<LineId>>,
    shape: Shape,
}

pub struct ManagedFile {
    texts: HashMap<LineId, Vec<u8>>,
    versions: Vec<Version>,
    next_id: u32,
}

impl ManagedFile {
    fn new(lines: Vec<Vec<u8>>, shape: Shape, writer: Option<Writer>) -> Self {
        let mut file = ManagedFile { texts: HashMap::new(), versions: Vec::new(), next_id: 0 };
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

    fn push(&mut self, lines: Vec<LineId>, shape: Shape, origin: Origin, writer: Option<Writer>) -> u64 {
        let number = self.versions.len() as u64;
        let info = VersionInfo { number, time: SystemTime::now(), origin, writer };
        self.versions.push(Version { info, lines: Arc::new(lines), shape });
        number
    }

    fn current(&self) -> &Version {
        self.versions.last().expect("a managed file always has version 0")
    }

    fn version(&self, number: u64) -> Result<&Version, EditError> {
        self.versions.get(number as usize).ok_or(EditError::UnknownVersion(number))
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

    fn replace(&mut self, base: u64, edits: Vec<Replace>, writer: Option<Writer>) -> Result<u64, EditError> {
        let current = self.current_number();
        if base != current {
            self.version(base)?;
            return Err(EditError::StaleBase { base, current });
        }
        let old = Arc::clone(&self.current().lines);
        let shape = self.current().shape;
        let mut cursor = 0;
        for (index, edit) in edits.iter().enumerate() {
            let begin = edit.start.saturating_sub(1);
            if edit.start == 0 || begin < cursor {
                return Err(EditError::Overlap { index });
            }
            if begin + edit.delete > old.len() {
                return Err(EditError::OutOfRange { index, lines: old.len() });
            }
            cursor = begin + edit.delete;
        }
        let mut merged: Vec<Vec<u8>> = Vec::with_capacity(old.len());
        let mut plan: Vec<Option<LineId>> = Vec::with_capacity(old.len());
        let mut position = 0;
        for edit in &edits {
            let begin = edit.start - 1;
            for id in &old[position..begin] {
                merged.push(self.texts[id].clone());
                plan.push(Some(*id));
            }
            for line in &edit.lines {
                merged.push(line.clone());
                plan.push(None);
            }
            position = begin + edit.delete;
        }
        for id in &old[position..] {
            merged.push(self.texts[id].clone());
            plan.push(Some(*id));
        }
        text::check(&merged).map_err(EditError::Rejected)?;
        let ids = plan.into_iter().zip(merged).map(|(kept, text)| kept.unwrap_or_else(|| self.store(text))).collect();
        Ok(self.push(ids, shape, Origin::Edit, writer))
    }

    fn observe(&mut self, bytes: &[u8], writer: Option<Writer>) -> Result<Option<u64>, Rejection> {
        if self.render(self.current()) == bytes {
            return Ok(None);
        }
        let (lines, shape) = text::split(bytes)?;
        let ids = lines.into_iter().map(|text| self.store(text)).collect();
        Ok(Some(self.push(ids, shape, Origin::External, writer)))
    }
}

#[derive(Default)]
pub struct Engine {
    files: HashMap<String, ManagedFile>,
}

pub struct Applied {
    pub version: u64,
    pub content: Vec<u8>,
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
        let file = match self.files.get_mut(path) {
            Some(file) => {
                file.observe(on_disk, None).map_err(EditError::Rejected)?;
                file
            }
            None => {
                let (lines, shape) = text::split(on_disk).map_err(EditError::Rejected)?;
                self.files.entry(path.to_owned()).or_insert(ManagedFile::new(lines, shape, writer.clone()))
            }
        };
        let base = base.unwrap_or_else(|| file.current_number());
        match file.replace(base, edits, writer) {
            Ok(version) => Ok(Applied { version, content: file.content(Some(version))? }),
            Err(err) => {
                if activating {
                    self.files.remove(path);
                }
                Err(err)
            }
        }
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
        let stale = engine.edit("f", b"x\n2\n", Some(0), vec![replace(1, 1, &["y"])], None);
        assert_eq!(stale.err(), Some(EditError::StaleBase { base: 0, current: 1 }));
        let overlap = engine.edit("f", b"x\n2\n", None, vec![replace(1, 2, &[]), replace(2, 0, &["z"])], None);
        assert_eq!(overlap.err(), Some(EditError::Overlap { index: 1 }));
        let range = engine.edit("f", b"x\n2\n", None, vec![replace(2, 2, &[])], None);
        assert_eq!(range.err(), Some(EditError::OutOfRange { index: 0, lines: 2 }));
        let newline = engine.edit("f", b"x\n2\n", None, vec![replace(1, 0, &["a\nb"])], None);
        assert_eq!(newline.err(), Some(EditError::Rejected(Rejection::LineBreakInLine { line: 1 })));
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
