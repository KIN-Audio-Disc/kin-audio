//! Pure-ASCII text fold for `kin-release-song/1`.
//!
//! Ports the retired Python `fold.py`: NFKD decomposition, ASCII-ignore and
//! whitespace collapse, preserving the canon's case (the canonical golden
//! fixture and pinned pairs `Ada Étoile` -> `Ada Etoile`, `Björk` -> `Bjork`
//! require case-preserving folds). The `NFKD` compatibility data lives in
//! `fold_table.rs`; the policy (whitespace collapse, empty-fold and printable
//! ASCII refusals) is here.

#[path = "fold_table.rs"]
mod fold_table;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FoldRefusal {
    pub code: &'static str,
    pub detail: String,
}

impl std::fmt::Display for FoldRefusal {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}: {}", self.code, self.detail)
    }
}

/// Python `str.isspace()` whitespace characters that can remain after
/// NFKD-to-ASCII filtering. The ASCII controls 0x1C..=0x1F are whitespace in
/// Python but not in Unicode `White_Space`, so they are listed explicitly.
fn is_fold_space(ch: char) -> bool {
    matches!(
        ch,
        '\t' | '\n'
            | '\u{000B}'
            | '\u{000C}'
            | '\r'
            | '\u{001C}'
            | '\u{001D}'
            | '\u{001E}'
            | '\u{001F}'
            | ' '
    )
}

fn fold_char(ch: char, out: &mut String) {
    let cp = ch as u32;
    if cp < 0x80 {
        out.push(ch);
        return;
    }
    if let Ok(index) = fold_table::NFKD_ASCII.binary_search_by_key(&cp, |(code, _)| *code) {
        out.push_str(fold_table::NFKD_ASCII[index].1);
    }
}

/// Return the printable-ASCII fold of `canon`, refusing an empty fold for a
/// non-empty canon or a non-printable ASCII result.
pub fn fold(canon: &str) -> Result<String, FoldRefusal> {
    let mut filtered = String::with_capacity(canon.len());
    for ch in canon.chars() {
        fold_char(ch, &mut filtered);
    }

    // Python `" ".join(value.decode("ascii").split())`: collapse every run of
    // whitespace to one space and drop leading/trailing whitespace.
    let mut folded = String::with_capacity(filtered.len());
    let mut in_token = false;
    for ch in filtered.chars() {
        if is_fold_space(ch) {
            in_token = false;
            continue;
        }
        if !in_token {
            if !folded.is_empty() {
                folded.push(' ');
            }
            in_token = true;
        }
        folded.push(ch);
    }

    if !canon.is_empty() && folded.is_empty() {
        return Err(FoldRefusal {
            code: "EMPTY_FOLD",
            detail: format!("empty fold for non-empty canon {:?}", canon),
        });
    }
    for ch in folded.chars() {
        let cp = ch as u32;
        if cp < 0x20 || cp > 0x7E {
            return Err(FoldRefusal {
                code: "BAD_FOLD",
                detail: format!("fold byte out of range in {:?}", canon),
            });
        }
    }
    Ok(folded)
}
