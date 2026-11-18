use std::collections::BTreeMap;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use crate::history::{EditError, Engine};
use crate::store::StoreError;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Snapshot {
    pub time: SystemTime,
    pub pins: BTreeMap<String, u64>,
}

fn valid(name: &str) -> bool {
    (1..=64).contains(&name.chars().count()) && !name.contains(['\t', '\n', '\r'])
}

impl Engine {
    pub fn snapshots(&self) -> impl Iterator<Item = (&str, &Snapshot)> {
        self.snapshots.iter().map(|(name, snapshot)| (name.as_str(), snapshot))
    }

    pub fn take_snapshot(&mut self, name: &str) -> Result<&Snapshot, EditError> {
        if !valid(name) {
            return Err(EditError::BadSnapshotName);
        }
        if self.snapshots.contains_key(name) {
            return Err(EditError::SnapshotExists(name.to_owned()));
        }
        let pins = self.files.iter().map(|(path, file)| (path.clone(), file.current_number())).collect();
        let snapshot = Snapshot { time: SystemTime::now(), pins };
        let secs = snapshot.time.duration_since(UNIX_EPOCH).unwrap_or_default().as_secs();
        self.snapshot_log.extend_from_slice(format!("snap\t{name}\t{secs}\n").as_bytes());
        for (path, version) in &snapshot.pins {
            self.snapshot_log.extend_from_slice(format!("pin\t{name}\t{version}\t{path}\n").as_bytes());
        }
        Ok(self.snapshots.entry(name.to_owned()).or_insert(snapshot))
    }

    pub fn drop_snapshot(&mut self, name: &str) -> Result<(), EditError> {
        self.snapshots.remove(name).ok_or_else(|| EditError::UnknownSnapshot(name.to_owned()))?;
        self.snapshot_log.extend_from_slice(format!("drop\t{name}\n").as_bytes());
        Ok(())
    }

    pub(crate) fn unpin(&mut self, path: &str) {
        for (name, snapshot) in self.snapshots.iter_mut() {
            if snapshot.pins.remove(path).is_some() {
                self.snapshot_log.extend_from_slice(format!("unpin\t{name}\t{path}\n").as_bytes());
            }
        }
    }

    pub(crate) fn load_snapshots(&mut self, log: &str) -> Result<(), StoreError> {
        let bad = || StoreError("damaged store: snapshot log".into());
        for line in log.lines().filter(|line| !line.is_empty()) {
            let fields: Vec<&str> = line.splitn(4, '\t').collect();
            match fields.as_slice() {
                ["snap", name, secs] => {
                    let time = UNIX_EPOCH + Duration::from_secs(secs.parse().map_err(|_| bad())?);
                    self.snapshots.insert((*name).to_owned(), Snapshot { time, pins: BTreeMap::new() });
                }
                ["pin", name, version, path] => {
                    let snapshot = self.snapshots.get_mut(*name).ok_or_else(bad)?;
                    snapshot.pins.insert((*path).to_owned(), version.parse().map_err(|_| bad())?);
                }
                ["unpin", name, path] => {
                    if let Some(snapshot) = self.snapshots.get_mut(*name) {
                        snapshot.pins.remove(*path);
                    }
                }
                ["drop", name] => {
                    self.snapshots.remove(*name);
                }
                _ => return Err(bad()),
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::Replace;

    fn replace(start: usize, lines: &[&str]) -> Replace {
        Replace { start, delete: 1, lines: lines.iter().map(|l| l.as_bytes().to_vec()).collect() }
    }

    #[test]
    fn a_snapshot_pins_every_managed_file_and_survives_a_reload() {
        let mut engine = Engine::default();
        engine.edit("a", b"1\n", None, vec![replace(1, &["one"])], None).unwrap();
        engine.edit("dir/b", b"1\n", None, vec![replace(1, &["uno"])], None).unwrap();
        let pins = engine.take_snapshot("before refactor").unwrap().pins.clone();
        assert_eq!(pins, BTreeMap::from([("a".to_string(), 1), ("dir/b".to_string(), 1)]));
        assert!(matches!(engine.take_snapshot("before refactor"), Err(EditError::SnapshotExists(_))));
        assert!(matches!(engine.take_snapshot("bad\tname"), Err(EditError::BadSnapshotName)));
        engine.take_snapshot("gone").unwrap();
        engine.drop_snapshot("gone").unwrap();

        let log = String::from_utf8(std::mem::take(&mut engine.snapshot_log)).unwrap();
        let mut reloaded = Engine::default();
        reloaded.load_snapshots(&log).unwrap();
        let names: Vec<&str> = reloaded.snapshots().map(|(name, _)| name).collect();
        assert_eq!(names, ["before refactor"]);
        assert_eq!(reloaded.snapshots().next().unwrap().1.pins, pins);
    }
}
