use std::collections::HashMap;

use crate::history::LineId;

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Line {
    Kept(LineId),
    New(Vec<u8>),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Hunk {
    pub start: usize,
    pub end: usize,
    pub lines: Vec<Line>,
}

impl Line {
    pub(crate) fn kept_id(&self) -> LineId {
        match self {
            Line::Kept(id) => *id,
            Line::New(_) => panic!("a line from a stored version is always kept"),
        }
    }
}

impl Hunk {
    fn is_insert(&self) -> bool {
        self.start == self.end
    }

    pub(crate) fn overlaps(&self, other: &Hunk) -> bool {
        match (self.is_insert(), other.is_insert()) {
            (true, true) => false,
            (true, false) => other.start < self.start && self.start < other.end,
            (false, true) => self.start < other.start && other.start < self.end,
            (false, false) => self.start < other.end && other.start < self.end,
        }
    }
}

#[derive(Debug, PartialEq, Eq)]
pub struct Clash {
    pub ours: usize,
    pub theirs: Vec<usize>,
}

#[derive(Debug, Default, PartialEq, Eq)]
pub struct Merged {
    pub lines: Vec<Line>,
    pub applied: usize,
    pub clashes: Vec<Clash>,
    pub same_gap_inserts: Vec<usize>,
}

pub fn changes(base: &[LineId], current: &[LineId]) -> Vec<Hunk> {
    let index: HashMap<LineId, usize> = base.iter().enumerate().map(|(i, id)| (*id, i)).collect();
    let mut hunks = Vec::new();
    let mut next = 0;
    let mut pending = Vec::new();
    for id in current {
        match index.get(id) {
            Some(&at) => {
                if at > next || !pending.is_empty() {
                    hunks.push(Hunk { start: next, end: at, lines: std::mem::take(&mut pending) });
                }
                next = at + 1;
            }
            None => pending.push(Line::Kept(*id)),
        }
    }
    if next < base.len() || !pending.is_empty() {
        hunks.push(Hunk { start: next, end: base.len(), lines: pending });
    }
    hunks
}

fn same_text(a: &[Line], b: &[Line], text: &impl Fn(LineId) -> Vec<u8>) -> bool {
    let bytes = |line: &Line| match line {
        Line::Kept(id) => text(*id),
        Line::New(bytes) => bytes.clone(),
    };
    a.len() == b.len() && a.iter().zip(b).all(|(x, y)| bytes(x) == bytes(y))
}

enum Verdict {
    Apply,
    Skip,
    Clash(Vec<usize>),
}

fn judge(hunk: &Hunk, theirs: &[Hunk], text: &impl Fn(LineId) -> Vec<u8>) -> Verdict {
    let touching: Vec<usize> = (0..theirs.len()).filter(|&t| hunk.overlaps(&theirs[t])).collect();
    let twin =
        theirs.iter().any(|t| t.start == hunk.start && t.end == hunk.end && same_text(&t.lines, &hunk.lines, text));
    if twin {
        return Verdict::Skip;
    }
    if touching.is_empty() {
        return Verdict::Apply;
    }
    let pure_deletes = hunk.lines.is_empty() && touching.iter().all(|&t| theirs[t].lines.is_empty());
    if pure_deletes { Verdict::Apply } else { Verdict::Clash(touching) }
}

pub fn merge(base: &[LineId], theirs: &[Hunk], ours: &[Hunk], text: impl Fn(LineId) -> Vec<u8>) -> Merged {
    let mut merged = Merged::default();
    let mut accepted: Vec<&Hunk> = Vec::new();
    for (index, hunk) in ours.iter().enumerate() {
        match judge(hunk, theirs, &text) {
            Verdict::Apply => {
                merged.applied += 1;
                accepted.push(hunk);
                if hunk.is_insert() && theirs.iter().any(|t| t.is_insert() && t.start == hunk.start) {
                    merged.same_gap_inserts.push(index);
                }
            }
            Verdict::Skip => {}
            Verdict::Clash(theirs) => merged.clashes.push(Clash { ours: index, theirs }),
        }
    }
    let mut removed = vec![false; base.len()];
    for hunk in theirs.iter().chain(accepted.iter().copied()) {
        removed[hunk.start..hunk.end].iter_mut().for_each(|r| *r = true);
    }
    for gap in 0..=base.len() {
        let at_gap = |hunks: &mut dyn Iterator<Item = &Hunk>, inserts: bool| -> Vec<Line> {
            hunks.filter(|h| h.start == gap && h.is_insert() == inserts).flat_map(|h| h.lines.clone()).collect()
        };
        merged.lines.extend(at_gap(&mut theirs.iter(), true));
        merged.lines.extend(at_gap(&mut accepted.iter().copied(), true));
        merged.lines.extend(at_gap(&mut theirs.iter(), false));
        merged.lines.extend(at_gap(&mut accepted.iter().copied(), false));
        if gap < base.len() && !removed[gap] {
            merged.lines.push(Line::Kept(base[gap]));
        }
    }
    merged
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Case {
        texts: HashMap<LineId, Vec<u8>>,
        base: Vec<LineId>,
        next: u32,
    }

    impl Case {
        fn new(lines: &[&str]) -> Case {
            let mut case = Case { texts: HashMap::new(), base: Vec::new(), next: 0 };
            case.base = lines.iter().map(|l| case.id(l)).collect();
            case
        }

        fn id(&mut self, text: &str) -> LineId {
            let id = LineId::new(self.next);
            self.next += 1;
            self.texts.insert(id, text.as_bytes().to_vec());
            id
        }

        fn apply(&mut self, hunks: &[(usize, usize, &[&str])]) -> Vec<LineId> {
            let hunks: Vec<Hunk> = hunks
                .iter()
                .map(|(start, end, lines)| Hunk {
                    start: *start,
                    end: *end,
                    lines: lines.iter().map(|l| Line::Kept(self.id(l))).collect(),
                })
                .collect();
            let merged = merge(&self.base, &[], &hunks, |_| Vec::new());
            merged.lines.iter().map(|l| if let Line::Kept(id) = l { *id } else { unreachable!() }).collect()
        }

        fn run(&self, current: &[LineId], ours: &[(usize, usize, &[&str])]) -> (Vec<String>, Merged) {
            let theirs = changes(&self.base, current);
            let ours: Vec<Hunk> = ours
                .iter()
                .map(|(start, end, lines)| Hunk {
                    start: *start,
                    end: *end,
                    lines: lines.iter().map(|l| Line::New(l.as_bytes().to_vec())).collect(),
                })
                .collect();
            let merged = merge(&self.base, &theirs, &ours, |id| self.texts[&id].clone());
            let text = merged
                .lines
                .iter()
                .map(|line| match line {
                    Line::Kept(id) => String::from_utf8(self.texts[id].clone()).unwrap(),
                    Line::New(bytes) => String::from_utf8(bytes.clone()).unwrap(),
                })
                .collect();
            (text, merged)
        }
    }

    const BASE: &[&str] = &["x", "y", "z", "w"];

    #[test]
    fn case_1_both_modify_the_same_line_differently() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &["X-theirs"])]);
        let (text, merged) = case.run(&current, &[(0, 1, &["X-ours"])]);
        assert_eq!(text, ["X-theirs", "y", "z", "w"]);
        assert_eq!(merged.clashes, vec![Clash { ours: 0, theirs: vec![0] }]);
    }

    #[test]
    fn case_2_both_modify_the_same_line_alike() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &["X"])]);
        let (text, merged) = case.run(&current, &[(0, 1, &["X"])]);
        assert_eq!(text, ["X", "y", "z", "w"]);
        assert!(merged.clashes.is_empty());
        assert_eq!(merged.applied, 0);
    }

    #[test]
    fn case_3_modify_against_delete() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &[])]);
        let (text, merged) = case.run(&current, &[(0, 1, &["X"])]);
        assert_eq!(text, ["y", "z", "w"]);
        assert_eq!(merged.clashes.len(), 1);
    }

    #[test]
    fn case_4_both_delete_the_same_line() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &[])]);
        let (text, merged) = case.run(&current, &[(0, 1, &[])]);
        assert_eq!(text, ["y", "z", "w"]);
        assert!(merged.clashes.is_empty());
    }

    #[test]
    fn case_5_different_inserts_in_one_gap_keep_both_theirs_first() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(1, 1, &["t"])]);
        let (text, merged) = case.run(&current, &[(1, 1, &["o"])]);
        assert_eq!(text, ["x", "t", "o", "y", "z", "w"]);
        assert!(merged.clashes.is_empty());
        assert_eq!(merged.same_gap_inserts, vec![0]);
    }

    #[test]
    fn case_6_identical_inserts_in_one_gap_keep_one() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(1, 1, &["import a"])]);
        let (text, merged) = case.run(&current, &[(1, 1, &["import a"])]);
        assert_eq!(text, ["x", "import a", "y", "z", "w"]);
        assert!(merged.same_gap_inserts.is_empty());
    }

    #[test]
    fn case_7_insert_after_a_line_the_other_deleted() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &[])]);
        let (text, merged) = case.run(&current, &[(1, 1, &["after x"])]);
        assert_eq!(text, ["after x", "y", "z", "w"]);
        assert!(merged.clashes.is_empty());
    }

    #[test]
    fn case_8_insert_beside_a_line_the_other_modified() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(1, 2, &["Y"])]);
        let (text, merged) = case.run(&current, &[(1, 1, &["before y"]), (2, 2, &["after y"])]);
        assert_eq!(text, ["x", "before y", "Y", "after y", "z", "w"]);
        assert!(merged.clashes.is_empty());
    }

    #[test]
    fn case_9_replacing_a_block_against_a_change_inside_it() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(1, 2, &["Y"])]);
        let (text, merged) = case.run(&current, &[(0, 3, &["block"])]);
        assert_eq!(text, ["x", "Y", "z", "w"]);
        assert_eq!(merged.clashes.len(), 1);
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 3, &["block"])]);
        let (_, merged) = case.run(&current, &[(2, 2, &["inside"])]);
        assert_eq!(merged.clashes.len(), 1);
    }

    #[test]
    fn case_10_modify_neighbouring_lines() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &["X"])]);
        let (text, merged) = case.run(&current, &[(1, 2, &["Y"])]);
        assert_eq!(text, ["X", "Y", "z", "w"]);
        assert!(merged.clashes.is_empty());
    }

    #[test]
    fn only_the_clashing_part_is_held_back() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 1, &["X-theirs"])]);
        let (text, merged) = case.run(&current, &[(0, 1, &["X-ours"]), (3, 4, &["W"])]);
        assert_eq!(text, ["X-theirs", "y", "z", "W"]);
        assert_eq!(merged.applied, 1);
        assert_eq!(merged.clashes, vec![Clash { ours: 0, theirs: vec![0] }]);
    }

    #[test]
    fn changes_finds_hunks_from_line_ids() {
        let mut case = Case::new(BASE);
        let current = case.apply(&[(0, 0, &["head"]), (1, 3, &["mid"]), (4, 4, &["tail"])]);
        let hunks = changes(&case.base, &current);
        let shape: Vec<(usize, usize, usize)> = hunks.iter().map(|h| (h.start, h.end, h.lines.len())).collect();
        assert_eq!(shape, [(0, 0, 1), (1, 3, 1), (4, 4, 1)]);
    }
}
