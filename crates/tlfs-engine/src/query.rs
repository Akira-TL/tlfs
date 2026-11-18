use std::collections::HashMap;
use std::time::SystemTime;

use crate::history::{Applied, EditError, Engine, LineId, ManagedFile, Origin, Writer};
use crate::merge::changes;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DiffHunk {
    pub old_start: usize,
    pub old: Vec<Vec<u8>>,
    pub new_start: usize,
    pub new: Vec<Vec<u8>>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BlameLine {
    pub version: u64,
    pub writer: Option<Writer>,
    pub text: Vec<u8>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Target {
    Version(u64),
    Time(SystemTime),
    Snapshot(String),
}

impl ManagedFile {
    pub fn diff(&self, from: u64, to: Option<u64>) -> Result<Vec<DiffHunk>, EditError> {
        let old = &self.version(from)?.lines;
        let new = match to {
            Some(to) => &self.version(to)?.lines,
            None => &self.current().lines,
        };
        let mut shift: isize = 0;
        let mut hunks = Vec::new();
        for hunk in changes(old, new) {
            let new_lines: Vec<LineId> = hunk.lines.iter().map(|line| line.kept_id()).collect();
            hunks.push(DiffHunk {
                old_start: hunk.start + 1,
                old: old[hunk.start..hunk.end].iter().map(|id| self.texts[id].clone()).collect(),
                new_start: (hunk.start as isize + shift) as usize + 1,
                new: new_lines.iter().map(|id| self.texts[id].clone()).collect(),
            });
            shift += new_lines.len() as isize - (hunk.end - hunk.start) as isize;
        }
        Ok(hunks)
    }

    pub fn blame(&self, version: Option<u64>) -> Result<Vec<BlameLine>, EditError> {
        let target = match version {
            Some(number) => self.version(number)?,
            None => self.current(),
        };
        let mut born: HashMap<LineId, usize> = HashMap::new();
        for (index, version) in self.versions[..=target.info.number as usize].iter().enumerate() {
            for id in version.lines.iter() {
                born.entry(*id).or_insert(index);
            }
        }
        Ok(target
            .lines
            .iter()
            .map(|id| {
                let origin = &self.versions[born[id]].info;
                BlameLine { version: origin.number, writer: origin.writer.clone(), text: self.texts[id].clone() }
            })
            .collect())
    }

    pub fn is_pruned(&self, number: u64) -> bool {
        self.versions.get(number as usize).is_some_and(|v| v.pruned)
    }

    pub fn version_at(&self, time: SystemTime) -> Option<u64> {
        self.versions.iter().rev().find(|v| v.info.time <= time).map(|v| v.info.number)
    }

    fn restore_to(&mut self, number: u64, writer: Option<Writer>) -> Result<Option<u64>, EditError> {
        let target = self.version(number)?;
        if target.lines == self.current().lines && target.shape == self.current().shape {
            return Ok(None);
        }
        let (lines, shape) = ((*target.lines).clone(), target.shape);
        Ok(Some(self.push(lines, shape, Origin::Restore, writer)))
    }
}

impl Engine {
    pub fn target_version(&self, path: &str, target: &Target) -> Result<Option<u64>, EditError> {
        let file = self.file(path).ok_or(EditError::NotManaged)?;
        match target {
            Target::Version(number) => Ok(Some(*number)),
            Target::Time(time) => Ok(file.version_at(*time)),
            Target::Snapshot(name) => {
                let snapshot = self.snapshots.get(name).ok_or_else(|| EditError::UnknownSnapshot(name.clone()))?;
                Ok(snapshot.pins.get(path).copied())
            }
        }
    }

    pub fn restore(
        &mut self,
        path: &str,
        on_disk: &[u8],
        target: &Target,
        writer: Option<Writer>,
    ) -> Result<Applied, EditError> {
        let number = self.target_version(path, target)?.ok_or(EditError::NoVersionAt)?;
        let file = self.files.get_mut(path).ok_or(EditError::NotManaged)?;
        file.observe(on_disk, None).map_err(EditError::Rejected)?;
        let version = file.restore_to(number, writer)?;
        let applied = Applied {
            version: version.unwrap_or_else(|| file.current_number()),
            created: version.is_some(),
            content: file.content(None)?,
            conflicts: Vec::new(),
            resolved: Vec::new(),
            same_gap_inserts: 0,
        };
        self.enforce_budget(path);
        Ok(applied)
    }

    pub fn managed_under<'a>(&'a self, dir: &'a str) -> impl Iterator<Item = &'a str> {
        self.files
            .keys()
            .map(String::as_str)
            .filter(move |path| dir.is_empty() || path.strip_prefix(dir).is_some_and(|rest| rest.starts_with('/')))
    }
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use super::*;
    use crate::Replace;

    fn replace(start: usize, delete: usize, lines: &[&str]) -> Replace {
        Replace { start, delete, lines: lines.iter().map(|l| l.as_bytes().to_vec()).collect() }
    }

    fn agent(name: &str) -> Option<Writer> {
        Some(Writer { uid: 1, pid: 2, program: "tool".into(), agent: Some(name.into()) })
    }

    fn texts(lines: &[Vec<u8>]) -> Vec<String> {
        lines.iter().map(|l| String::from_utf8(l.clone()).unwrap()).collect()
    }

    fn sample() -> Engine {
        let mut engine = Engine::default();
        engine.edit("f", b"a\nb\nc\nd\n", None, vec![replace(2, 1, &["B"])], agent("one")).unwrap();
        engine.edit("f", b"a\nB\nc\nd\n", None, vec![replace(4, 1, &["D", "E"])], agent("two")).unwrap();
        engine
    }

    #[test]
    fn diff_lists_changed_regions_with_positions_on_both_sides() {
        let engine = sample();
        let hunks = engine.file("f").unwrap().diff(0, None).unwrap();
        let shape: Vec<_> = hunks.iter().map(|h| (h.old_start, texts(&h.old), h.new_start, texts(&h.new))).collect();
        assert_eq!(
            shape,
            vec![
                (2, vec!["b".to_string()], 2, vec!["B".to_string()]),
                (4, vec!["d".into()], 4, vec!["D".into(), "E".into()])
            ]
        );
        assert!(engine.file("f").unwrap().diff(2, Some(2)).unwrap().is_empty());
    }

    #[test]
    fn blame_names_the_version_and_writer_that_introduced_each_line() {
        let engine = sample();
        let blame = engine.file("f").unwrap().blame(None).unwrap();
        let shape: Vec<_> =
            blame.iter().map(|l| (l.version, l.writer.as_ref().and_then(|w| w.agent.clone()))).collect();
        assert_eq!(
            shape,
            vec![
                (0, Some("one".into())),
                (1, Some("one".into())),
                (0, Some("one".into())),
                (2, Some("two".into())),
                (2, Some("two".into())),
            ]
        );
    }

    #[test]
    fn restoring_makes_a_new_version_with_the_old_content() {
        let mut engine = sample();
        let current = engine.file("f").unwrap().content(None).unwrap();
        let restored = engine.restore("f", &current, &Target::Version(0), agent("user")).unwrap();
        assert!(restored.created);
        assert_eq!(restored.content, b"a\nb\nc\nd\n");
        assert_eq!(engine.file("f").unwrap().history().last().unwrap().origin, Origin::Restore);
        let again = engine.restore("f", &restored.content, &Target::Version(0), None).unwrap();
        assert!(!again.created);
    }

    #[test]
    fn a_time_picks_the_last_version_not_after_it() {
        let engine = sample();
        let file = engine.file("f").unwrap();
        let first = file.history().next().unwrap().time;
        assert_eq!(file.version_at(first), Some(file.history().filter(|v| v.time <= first).last().unwrap().number));
        assert_eq!(file.version_at(first - Duration::from_secs(1)), None);
    }
}
