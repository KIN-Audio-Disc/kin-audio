//! Pure-ASCII text fold for the pica wire (`CATALOG.md` §7).
//!
//! Port of the retired `picapack.fold`: `unicodedata.normalize("NFKD",
//! s.casefold())` filtered to ASCII, then whitespace collapse. The NFKD +
//! casefold data lives in `fold_table.rs`; the policy (whitespace collapse,
//! empty-fold and printable-ASCII refusals) is here.

#[path = "fold_table.rs"]
mod fold_table;

use crate::cover::{pack_error, PackError};

/// Python `str.isspace()` whitespace characters that can remain after the
/// ASCII filter. The ASCII controls 0x1C..=0x1F are whitespace in Python but
/// not in Unicode `White_Space`, so they are listed explicitly.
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

/// Fold one character to its ASCII replacement.
///
/// ASCII is `to_ascii_lowercase` (Python's `str.casefold()` on ASCII); every
/// non-ASCII code point is the committed NFKD+casefold table, and an absent
/// code point folds to the empty string (ASCII-ignore).
fn fold_char(ch: char, out: &mut String) {
    let cp = ch as u32;
    if cp < 0x80 {
        out.push(ch.to_ascii_lowercase());
        return;
    }
    if let Ok(index) = fold_table::FOLD_ASCII.binary_search_by_key(&cp, |(code, _)| *code) {
        out.push_str(fold_table::FOLD_ASCII[index].1);
    }
}

/// Python's `repr()` of a string, for refusal text parity (`%r`).
pub fn py_repr(s: &str) -> String {
    let quote = if s.contains('\'') && !s.contains('"') {
        '"'
    } else {
        '\''
    };
    let mut out = String::with_capacity(s.len() + 2);
    out.push(quote);
    for ch in s.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if c == quote => {
                out.push('\\');
                out.push(c);
            }
            c if (c as u32) < 0x20 || (c as u32) == 0x7F => {
                out.push_str(&format!("\\x{:02x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push(quote);
    out
}

/// Canonical UTF-8 -> ASCII fold: casefold, strip diacritics, trim, collapse
/// whitespace. The result is printable ASCII 0x20..0x7E and non-empty when the
/// canonical form is non-empty.
pub fn fold(s: &str) -> Result<String, PackError> {
    let mut filtered = String::with_capacity(s.len());
    for ch in s.chars() {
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

    if !s.is_empty() && folded.is_empty() {
        return pack_error(format!("empty fold for non-empty title {}", py_repr(s)));
    }
    for ch in folded.chars() {
        let cp = ch as u32;
        if cp < 0x20 || cp > 0x7E {
            return pack_error(format!("fold byte out of range in {}", py_repr(s)));
        }
    }
    Ok(folded)
}
