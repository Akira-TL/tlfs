pub const BLOCK_SIZE: usize = 4096;
pub const BLOCK_HEADER: usize = 32;
pub const DIR_ENTRY: usize = 4;
pub const RECORD_HEADER: usize = 6;
pub const RECORD_MAX: usize = 512;
pub const RECORDS_PER_LINE: usize = 8;
pub const LINE_MAX: usize = RECORD_MAX * RECORDS_PER_LINE;
pub const BUDGET_BLOCKS: usize = 64;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Eol {
    Lf,
    CrLf,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Shape {
    pub eol: Eol,
    pub final_newline: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Rejection {
    NotUtf8,
    HasNul,
    LineBreakInLine { line: usize },
    LineTooLong { line: usize, len: usize },
    TooLarge { blocks: usize },
}

impl std::fmt::Display for Rejection {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Rejection::NotUtf8 => write!(f, "not valid UTF-8"),
            Rejection::HasNul => write!(f, "contains a NUL byte"),
            Rejection::LineBreakInLine { line } => write!(f, "line {line} contains a line break"),
            Rejection::LineTooLong { line, len } => write!(f, "line {line} is {len} bytes, the limit is {LINE_MAX}"),
            Rejection::TooLarge { blocks } => write!(f, "needs {blocks} blocks, the limit is {BUDGET_BLOCKS}"),
        }
    }
}

pub fn split(bytes: &[u8]) -> Result<(Vec<Vec<u8>>, Shape), Rejection> {
    if bytes.contains(&0) {
        return Err(Rejection::HasNul);
    }
    if std::str::from_utf8(bytes).is_err() {
        return Err(Rejection::NotUtf8);
    }
    let newlines = bytes.iter().filter(|&&b| b == b'\n').count();
    let crlf = bytes.windows(2).filter(|w| w == b"\r\n").count();
    let eol = if newlines > 0 && crlf == newlines { Eol::CrLf } else { Eol::Lf };
    let final_newline = bytes.last() == Some(&b'\n');
    let body = if final_newline { &bytes[..bytes.len() - 1] } else { bytes };
    let mut lines: Vec<Vec<u8>> =
        if bytes.is_empty() { Vec::new() } else { body.split(|&b| b == b'\n').map(<[u8]>::to_vec).collect() };
    if eol == Eol::CrLf {
        for line in &mut lines {
            line.pop_if(|b| *b == b'\r');
        }
    }
    let shape = Shape { eol, final_newline };
    check(&lines)?;
    Ok((lines, shape))
}

pub fn render<'a>(lines: impl IntoIterator<Item = &'a [u8]>, shape: Shape) -> Vec<u8> {
    let separator: &[u8] = match shape.eol {
        Eol::Lf => b"\n",
        Eol::CrLf => b"\r\n",
    };
    let mut out = Vec::new();
    let mut any = false;
    for line in lines {
        if any {
            out.extend_from_slice(separator);
        }
        out.extend_from_slice(line);
        any = true;
    }
    if any && shape.final_newline {
        out.extend_from_slice(separator);
    }
    out
}

pub fn check(lines: &[Vec<u8>]) -> Result<(), Rejection> {
    for (index, line) in lines.iter().enumerate() {
        if line.contains(&b'\n') {
            return Err(Rejection::LineBreakInLine { line: index + 1 });
        }
        if line.len() > LINE_MAX {
            return Err(Rejection::LineTooLong { line: index + 1, len: line.len() });
        }
    }
    let blocks = blocks_needed(lines.iter().map(Vec::len));
    if blocks > BUDGET_BLOCKS {
        return Err(Rejection::TooLarge { blocks });
    }
    Ok(())
}

pub fn blocks_needed(line_lengths: impl IntoIterator<Item = usize>) -> usize {
    let room = BLOCK_SIZE - BLOCK_HEADER;
    let mut blocks = 0;
    let mut free = 0;
    for len in line_lengths {
        let records = len.div_ceil(RECORD_MAX).max(1);
        for record in 0..records {
            let content = (len - record * RECORD_MAX).min(RECORD_MAX);
            let need = DIR_ENTRY + RECORD_HEADER + content;
            if need > free {
                blocks += 1;
                free = room;
            }
            free -= need;
        }
    }
    blocks
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn round_trips_line_endings() {
        for text in ["a\nb\n", "a\nb", "a\r\nb\r\n", "", "\n", "x\r\ny"] {
            let (lines, shape) = split(text.as_bytes()).unwrap();
            assert_eq!(render(lines.iter().map(Vec::as_slice), shape), text.as_bytes(), "{text:?}");
        }
    }

    #[test]
    fn mixed_endings_keep_carriage_returns_in_lines() {
        let (lines, shape) = split(b"a\r\nb\n").unwrap();
        assert_eq!(shape.eol, Eol::Lf);
        assert_eq!(lines, vec![b"a\r".to_vec(), b"b".to_vec()]);
    }

    #[test]
    fn rejects_binary_and_oversized_text() {
        assert_eq!(split(b"a\0b"), Err(Rejection::HasNul));
        assert_eq!(split(&[0xff, 0xfe]), Err(Rejection::NotUtf8));
        let long = vec![b'x'; LINE_MAX + 1];
        assert!(matches!(split(&long), Err(Rejection::LineTooLong { line: 1, .. })));
        let big = "y".repeat(4000) + "\n";
        assert!(matches!(split(big.repeat(80).as_bytes()), Err(Rejection::TooLarge { .. })));
    }

    #[test]
    fn short_lines_pack_densely() {
        assert_eq!(blocks_needed(std::iter::repeat_n(40, 800)), 10);
    }
}
