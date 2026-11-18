use std::collections::{BTreeMap, HashSet};

use crate::history::{Applied, EditError, Engine, ManagedFile, Replace, Writer};

pub struct FileEdit {
    pub path: String,
    pub on_disk: Vec<u8>,
    pub base: Option<u64>,
    pub replaces: Vec<Replace>,
}

pub struct GroupApplied {
    pub group: Option<u64>,
    pub files: Vec<(String, Applied)>,
}

struct Backup {
    files: BTreeMap<String, Option<ManagedFile>>,
    keys: usize,
    highest_key: u64,
    last_conflict: u64,
}

impl Engine {
    fn backup<'a>(&self, paths: impl Iterator<Item = &'a str>) -> Backup {
        Backup {
            files: paths.map(|path| (path.to_owned(), self.files.get(path).cloned())).collect(),
            keys: self.keys.len(),
            highest_key: self.highest_key,
            last_conflict: self.last_conflict,
        }
    }

    fn roll_back(&mut self, backup: Backup) {
        for (path, file) in backup.files {
            match file {
                Some(file) => self.files.insert(path, file),
                None => self.files.remove(&path),
            };
        }
        self.keys.truncate(backup.keys);
        self.highest_key = backup.highest_key;
        self.last_conflict = backup.last_conflict;
    }

    fn tag(&mut self, applied: &[(String, Applied)]) -> Option<u64> {
        if applied.len() < 2 || applied.iter().all(|(_, a)| !a.created) {
            return None;
        }
        self.last_group += 1;
        let group = self.last_group;
        for (path, result) in applied.iter().filter(|(_, a)| a.created) {
            if let Some(file) = self.files.get_mut(path) {
                file.versions[result.version as usize].info.group = Some(group);
            }
        }
        Some(group)
    }

    pub fn edit_many(
        &mut self,
        edits: Vec<FileEdit>,
        writer: Option<Writer>,
    ) -> Result<GroupApplied, (String, EditError)> {
        let mut seen = HashSet::new();
        if let Some(twice) = edits.iter().find(|e| !seen.insert(e.path.as_str())) {
            return Err((twice.path.clone(), EditError::DuplicateFile(twice.path.clone())));
        }
        let backup = self.backup(edits.iter().map(|e| e.path.as_str()));
        let mut files = Vec::with_capacity(edits.len());
        for edit in edits {
            match self.edit(&edit.path, &edit.on_disk, edit.base, edit.replaces, writer.clone()) {
                Ok(applied) => files.push((edit.path, applied)),
                Err(err) => {
                    self.roll_back(backup);
                    return Err((edit.path, err));
                }
            }
        }
        let group = self.tag(&files);
        Ok(GroupApplied { group, files })
    }

    pub fn group_members(&self, group: u64) -> Vec<String> {
        let mut paths: Vec<String> = self
            .files
            .iter()
            .filter(|(_, file)| file.versions.iter().any(|v| v.info.group == Some(group)))
            .map(|(path, _)| path.clone())
            .collect();
        paths.sort();
        paths
    }

    pub fn undo_group(
        &mut self,
        group: u64,
        mut on_disk: impl FnMut(&str) -> Vec<u8>,
        writer: Option<Writer>,
    ) -> Result<GroupApplied, (String, EditError)> {
        let paths = self.group_members(group);
        if paths.is_empty() {
            return Err((String::new(), EditError::UnknownGroup(group)));
        }
        let backup = self.backup(paths.iter().map(String::as_str));
        let mut files = Vec::new();
        for path in paths {
            let file = &self.files[&path];
            let first = file.versions.iter().find(|v| v.info.group == Some(group)).map(|v| v.info.number).unwrap_or(0);
            let target = crate::Target::Version(first.saturating_sub(1));
            let bytes = on_disk(&path);
            match self.restore(&path, &bytes, &target, writer.clone()) {
                Ok(applied) => files.push((path, applied)),
                Err(err) => {
                    self.roll_back(backup);
                    return Err((path, err));
                }
            }
        }
        let group = self.tag(&files);
        Ok(GroupApplied { group, files })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::Origin;

    fn edit(path: &str, on_disk: &str, start: usize, delete: usize, lines: &[&str]) -> FileEdit {
        FileEdit {
            path: path.into(),
            on_disk: on_disk.as_bytes().to_vec(),
            base: None,
            replaces: vec![Replace { start, delete, lines: lines.iter().map(|l| l.as_bytes().to_vec()).collect() }],
        }
    }

    fn content(engine: &Engine, path: &str) -> String {
        String::from_utf8(engine.file(path).unwrap().content(None).unwrap()).unwrap()
    }

    #[test]
    fn a_multi_file_edit_lands_as_one_group() {
        let mut engine = Engine::default();
        let result = engine
            .edit_many(vec![edit("a", "fn f()\n", 1, 1, &["fn f(x)"]), edit("b", "f()\n", 1, 1, &["f(1)"])], None)
            .unwrap();
        assert_eq!(result.group, Some(1));
        assert_eq!((content(&engine, "a"), content(&engine, "b")), ("fn f(x)\n".into(), "f(1)\n".into()));
        for path in ["a", "b"] {
            let last = engine.file(path).unwrap().history().last().unwrap().clone();
            assert_eq!((last.group, last.origin), (Some(1), Origin::Edit));
        }
        assert_eq!(engine.group_members(1), ["a", "b"]);
    }

    #[test]
    fn one_bad_file_leaves_every_file_as_it_was() {
        let mut engine = Engine::default();
        engine.edit_many(vec![edit("a", "1\n", 1, 1, &["one"])], None).unwrap();
        let before = engine.file("a").unwrap().current_number();
        let failed = engine.edit_many(vec![edit("a", "one\n", 1, 1, &["two"]), edit("b", "x\n", 9, 0, &["far"])], None);
        assert!(matches!(failed, Err((path, EditError::OutOfRange { .. })) if path == "b"));
        assert_eq!(engine.file("a").unwrap().current_number(), before);
        assert!(engine.file("b").is_none());
        assert!(engine.pending().index.starts_with(b"1\ta\n"));
        assert!(matches!(
            engine.edit_many(vec![edit("a", "one\n", 1, 0, &["x"]), edit("a", "one\n", 1, 0, &["y"])], None),
            Err((_, EditError::DuplicateFile(_)))
        ));
    }

    #[test]
    fn a_group_is_undone_on_every_file_at_once() {
        let mut engine = Engine::default();
        engine.edit_many(vec![edit("a", "1\n", 1, 1, &["one"]), edit("b", "1\n", 1, 1, &["uno"])], None).unwrap();
        let group = engine
            .edit_many(vec![edit("a", "one\n", 1, 1, &["two"]), edit("b", "uno\n", 1, 1, &["dos"])], None)
            .unwrap()
            .group
            .unwrap();
        let undone = engine.undo_group(group, content_bytes, None).unwrap();
        assert!(undone.group.is_some() && undone.group != Some(group));
        assert_eq!((content(&engine, "a"), content(&engine, "b")), ("one\n".into(), "uno\n".into()));
        assert!(matches!(engine.undo_group(99, |_| Vec::new(), None), Err((_, EditError::UnknownGroup(99)))));
    }

    fn content_bytes(path: &str) -> Vec<u8> {
        match path {
            "a" => b"two\n".to_vec(),
            _ => b"dos\n".to_vec(),
        }
    }
}
