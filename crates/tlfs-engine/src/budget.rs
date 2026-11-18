use std::collections::{BTreeSet, HashSet};
use std::sync::Arc;

use crate::history::{EditError, Engine, LineId, ManagedFile, Version, Writer};
use crate::merge::changes;
use crate::text::{self, BLOCK_HEADER, BLOCK_SIZE, BUDGET_BLOCKS};

const VERSION_COST: usize = 64;
const PRUNED_RUN_COST: usize = 24;

pub(crate) fn log_cost(previous: Option<&[LineId]>, lines: &[LineId]) -> usize {
    VERSION_COST
        + match previous {
            Some(previous) => 2 * changes(previous, lines).iter().map(|h| 12 + 4 * h.lines.len()).sum::<usize>(),
            None => 4 * lines.len(),
        }
}

impl ManagedFile {
    fn retained(&self) -> impl Iterator<Item = &Version> {
        self.versions.iter().filter(|v| !v.pruned)
    }

    pub fn usage_blocks(&self) -> usize {
        let live: BTreeSet<LineId> = self.retained().flat_map(|v| v.lines.iter().copied()).collect();
        let records = text::blocks_needed(live.iter().map(|id| self.texts[id].len()));
        let runs = self.versions.iter().zip(self.versions.iter().skip(1)).filter(|(a, b)| !a.pruned && b.pruned).count()
            + self.versions.first().is_some_and(|v| v.pruned) as usize;
        let log: usize = self.retained().map(|v| v.cost).sum::<usize>() + runs * PRUNED_RUN_COST;
        records + log.div_ceil(BLOCK_SIZE - BLOCK_HEADER)
    }

    fn oldest_prunable(&self, protected: &HashSet<u64>) -> Option<usize> {
        let current = self.current_number();
        self.versions.iter().position(|v| !v.pruned && v.info.number != current && !protected.contains(&v.info.number))
    }

    fn prune(&mut self, index: usize) {
        self.versions[index] = Version::cleared(index as u64);
        let previous = self.versions[..index].iter().rev().find(|v| !v.pruned).map(|v| Arc::clone(&v.lines));
        if let Some(next) = self.versions[index + 1..].iter_mut().find(|v| !v.pruned) {
            next.cost = log_cost(previous.as_deref().map(Vec::as_slice), &next.lines);
        }
    }

    fn compact(&mut self) {
        let live: HashSet<LineId> = self.retained().flat_map(|v| v.lines.iter().copied()).collect();
        self.texts.retain(|id, _| live.contains(id));
        self.sink.rewrite();
    }
}

impl Engine {
    fn protected(&self, path: &str) -> HashSet<u64> {
        let pinned = self.snapshots.values().filter_map(|s| s.pins.get(path).copied());
        let disputed = self
            .files
            .get(path)
            .into_iter()
            .flat_map(|f| f.conflicts.iter().filter(|c| !c.resolved).flat_map(|c| [c.base, c.against]));
        pinned.chain(disputed).collect()
    }

    pub fn enforce_budget(&mut self, path: &str) -> usize {
        let protected = self.protected(path);
        let Some(file) = self.files.get_mut(path) else { return 0 };
        let mut pruned = 0;
        while file.usage_blocks() > BUDGET_BLOCKS {
            let Some(index) = file.oldest_prunable(&protected) else { break };
            file.prune(index);
            pruned += 1;
        }
        if pruned > 0 {
            file.compact();
        }
        pruned
    }

    pub fn prune_for_space(&mut self, blocks: usize) -> usize {
        let paths: Vec<String> = self.files.keys().cloned().collect();
        let protected: Vec<HashSet<u64>> = paths.iter().map(|p| self.protected(p)).collect();
        let mut touched = HashSet::new();
        let mut freed = 0;
        let mut pruned = 0;
        while freed < blocks {
            let oldest = paths
                .iter()
                .enumerate()
                .filter_map(|(n, path)| {
                    let file = &self.files[path];
                    file.oldest_prunable(&protected[n]).map(|index| (file.versions[index].info.time, n, index))
                })
                .min();
            let Some((_, n, index)) = oldest else { break };
            let file = self.files.get_mut(&paths[n]).expect("listed above");
            let before = file.usage_blocks();
            file.prune(index);
            freed += before.saturating_sub(file.usage_blocks());
            touched.insert(n);
            pruned += 1;
        }
        for n in touched {
            if let Some(file) = self.files.get_mut(&paths[n]) {
                file.compact();
            }
        }
        pruned
    }

    pub(crate) fn register(&mut self, path: &str, file: ManagedFile) {
        self.files.insert(path.to_owned(), file);
        self.highest_key += 1;
        self.keys.push((self.highest_key, path.to_owned()));
    }

    pub fn manage(&mut self, path: &str, on_disk: &[u8], writer: Option<Writer>) -> Result<u64, EditError> {
        if let Some(file) = self.files.get(path) {
            return Ok(file.current_number());
        }
        let (lines, shape) = text::split(on_disk).map_err(EditError::Rejected)?;
        self.register(path, ManagedFile::new(lines, shape, writer));
        Ok(0)
    }

    pub fn release(&mut self, path: &str, confirmed: bool) -> Result<(), EditError> {
        let file = self.files.get(path).ok_or(EditError::NotManaged)?;
        let open = file.conflicts.iter().filter(|c| !c.resolved).count();
        let pinned: Vec<&str> =
            self.snapshots.iter().filter(|(_, s)| s.pins.contains_key(path)).map(|(name, _)| name.as_str()).collect();
        let mut reasons = Vec::new();
        if open > 0 {
            reasons.push(format!("{open} unresolved conflict(s)"));
        }
        if !pinned.is_empty() {
            reasons.push(format!("pinned by snapshot(s) {}", pinned.join(", ")));
        }
        if !reasons.is_empty() && !confirmed {
            return Err(EditError::NeedsConfirmation(reasons.join("; ")));
        }
        self.unpin(path);
        self.unmanage(path);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{Replace, Target};

    fn replace(start: usize, delete: usize, lines: &[&str]) -> Replace {
        Replace { start, delete, lines: lines.iter().map(|l| l.as_bytes().to_vec()).collect() }
    }

    fn churn(engine: &mut Engine, path: &str, rounds: usize, width: usize) {
        for n in 0..rounds {
            let on_disk = engine.file(path).unwrap().content(None).unwrap();
            let line = format!("{n:04} {}", "x".repeat(width));
            engine.edit(path, &on_disk, None, vec![replace(1, 1, &[&line])], None).unwrap();
        }
    }

    #[test]
    fn history_is_trimmed_from_the_oldest_end_to_stay_within_the_budget() {
        let mut engine = Engine::default();
        let start: String = (0..400).map(|n| format!("line {n} {}\n", "y".repeat(60))).collect();
        engine.edit("f", start.as_bytes(), None, vec![replace(1, 1, &["first"])], None).unwrap();
        churn(&mut engine, "f", 400, 1000);
        let file = engine.file("f").unwrap();
        assert!(file.usage_blocks() <= BUDGET_BLOCKS, "{}", file.usage_blocks());
        let pruned: Vec<bool> = file.versions.iter().map(|v| v.pruned).collect();
        let first_kept = pruned.iter().position(|p| !p).unwrap();
        assert!(first_kept > 0 && pruned[first_kept..].iter().all(|p| !p));
        assert!(matches!(file.content(Some(0)), Err(EditError::Pruned(0))));
        assert_eq!(file.content(None).unwrap(), engine.file("f").unwrap().content(None).unwrap());
    }

    #[test]
    fn snapshots_and_open_conflicts_protect_their_versions() {
        let mut engine = Engine::default();
        let start: String = (0..400).map(|n| format!("line {n} {}\n", "y".repeat(60))).collect();
        engine.edit("f", start.as_bytes(), None, vec![replace(1, 1, &["first"])], None).unwrap();
        engine.take_snapshot("keep").unwrap();
        churn(&mut engine, "f", 400, 1000);
        let file = engine.file("f").unwrap();
        assert!(!file.versions[1].pruned);
        assert!(file.versions[2].pruned);
        let restored = engine.restore("f", &file.content(None).unwrap(), &Target::Snapshot("keep".into()), None);
        assert!(restored.is_ok());
    }

    #[test]
    fn space_pressure_trims_the_oldest_versions_across_files() {
        let mut engine = Engine::default();
        for path in ["a", "b"] {
            engine.edit(path, b"1\n", None, vec![replace(1, 1, &["one"])], None).unwrap();
            churn(&mut engine, path, 30, 1000);
        }
        let pruned = engine.prune_for_space(1);
        assert!(pruned >= 1);
        assert!(engine.file("a").unwrap().versions[0].pruned);
        assert!(!engine.file("b").unwrap().versions[0].pruned);
    }

    #[test]
    fn manage_and_release_bracket_line_management() {
        let mut engine = Engine::default();
        assert_eq!(engine.manage("f", b"a\n", None), Ok(0));
        assert_eq!(engine.manage("f", b"a\n", None), Ok(0));
        assert!(matches!(engine.manage("bin", b"\0", None), Err(EditError::Rejected(_))));
        engine.take_snapshot("s").unwrap();
        assert!(matches!(engine.release("f", false), Err(EditError::NeedsConfirmation(_))));
        engine.release("f", true).unwrap();
        assert!(engine.file("f").is_none());
        assert!(engine.snapshots().all(|(_, s)| !s.pins.contains_key("f")));
        assert!(matches!(engine.release("f", true), Err(EditError::NotManaged)));
    }
}
