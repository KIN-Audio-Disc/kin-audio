//! A small, dependency-free regex matcher for the schema `pattern` subset.
//!
//! The catalog schemas use anchored patterns, character classes, groups,
//! alternation, escapes and bounded/unbounded quantifiers. This module parses
//! that subset and reports `re.search`-style existence matches. It is not a
//! general regex engine; an unsupported construct is treated as a literal
//! where that is safe or fails to match, never panics.

#[derive(Clone, Debug)]
enum ClassItem {
    Char(char),
    Range(char, char),
    Digit,
    NotDigit,
    Word,
    NotWord,
    Space,
    NotSpace,
}

#[derive(Clone, Debug)]
enum Node {
    Empty,
    Char(char),
    Any,
    Class {
        negated: bool,
        items: Vec<ClassItem>,
    },
    Start,
    End,
    EndStrict,
    Group(Box<Node>),
    Seq(Vec<Node>),
    Alt(Vec<Node>),
    Repeat {
        node: Box<Node>,
        min: usize,
        max: Option<usize>,
    },
}

struct Parser<'a> {
    chars: &'a [char],
    pos: usize,
}

impl<'a> Parser<'a> {
    fn new(chars: &'a [char]) -> Self {
        Self { chars, pos: 0 }
    }

    fn peek(&self) -> Option<char> {
        self.chars.get(self.pos).copied()
    }

    fn bump(&mut self) -> Option<char> {
        let ch = self.peek();
        if ch.is_some() {
            self.pos += 1;
        }
        ch
    }

    fn parse(&mut self) -> Node {
        self.parse_alt()
    }

    fn parse_alt(&mut self) -> Node {
        let mut branches = vec![self.parse_seq()];
        while self.peek() == Some('|') {
            self.bump();
            branches.push(self.parse_seq());
        }
        if branches.len() == 1 {
            branches.pop().unwrap_or(Node::Empty)
        } else {
            Node::Alt(branches)
        }
    }

    fn parse_seq(&mut self) -> Node {
        let mut items = Vec::new();
        while let Some(ch) = self.peek() {
            if ch == ')' || ch == '|' {
                break;
            }
            items.push(self.parse_piece());
        }
        if items.len() == 1 {
            items.pop().unwrap_or(Node::Empty)
        } else {
            Node::Seq(items)
        }
    }

    fn parse_piece(&mut self) -> Node {
        let atom = self.parse_atom();
        match self.peek() {
            Some('*') => {
                self.bump();
                Node::Repeat {
                    node: Box::new(atom),
                    min: 0,
                    max: None,
                }
            }
            Some('+') => {
                self.bump();
                Node::Repeat {
                    node: Box::new(atom),
                    min: 1,
                    max: None,
                }
            }
            Some('?') => {
                self.bump();
                Node::Repeat {
                    node: Box::new(atom),
                    min: 0,
                    max: Some(1),
                }
            }
            Some('{') => self.parse_brace(atom),
            _ => atom,
        }
    }

    fn parse_brace(&mut self, atom: Node) -> Node {
        let save = self.pos;
        self.bump(); // '{'
        let mut min_text = String::new();
        while let Some(ch) = self.peek() {
            if ch.is_ascii_digit() {
                min_text.push(ch);
                self.bump();
            } else {
                break;
            }
        }
        if min_text.is_empty() {
            self.pos = save;
            return atom;
        }
        let min = min_text.parse::<usize>().unwrap_or(0);
        let mut max = Some(min);
        if self.peek() == Some(',') {
            self.bump();
            let mut max_text = String::new();
            while let Some(ch) = self.peek() {
                if ch.is_ascii_digit() {
                    max_text.push(ch);
                    self.bump();
                } else {
                    break;
                }
            }
            max = if max_text.is_empty() {
                None
            } else {
                Some(max_text.parse::<usize>().unwrap_or(min))
            };
        }
        if self.peek() == Some('}') {
            self.bump();
            Node::Repeat {
                node: Box::new(atom),
                min,
                max,
            }
        } else {
            self.pos = save;
            atom
        }
    }

    fn parse_atom(&mut self) -> Node {
        match self.bump() {
            Some('(') => {
                let inner = self.parse_alt();
                if self.peek() == Some(')') {
                    self.bump();
                }
                Node::Group(Box::new(inner))
            }
            Some('[') => self.parse_class(),
            Some('.') => Node::Any,
            Some('^') => Node::Start,
            Some('$') => Node::End,
            Some('\\') => match self.bump() {
                Some('d') => Node::Class {
                    negated: false,
                    items: vec![ClassItem::Digit],
                },
                Some('D') => Node::Class {
                    negated: false,
                    items: vec![ClassItem::NotDigit],
                },
                Some('w') => Node::Class {
                    negated: false,
                    items: vec![ClassItem::Word],
                },
                Some('W') => Node::Class {
                    negated: false,
                    items: vec![ClassItem::NotWord],
                },
                Some('s') => Node::Class {
                    negated: false,
                    items: vec![ClassItem::Space],
                },
                Some('S') => Node::Class {
                    negated: false,
                    items: vec![ClassItem::NotSpace],
                },
                Some('Z') | Some('z') => Node::EndStrict,
                Some('A') => Node::Start,
                Some(ch) => Node::Char(ch),
                None => Node::Char('\\'),
            },
            Some(ch) => Node::Char(ch),
            None => Node::Empty,
        }
    }

    fn parse_class(&mut self) -> Node {
        let negated = if self.peek() == Some('^') {
            self.bump();
            true
        } else {
            false
        };
        let mut items = Vec::new();
        let mut first = true;
        loop {
            let ch = match self.peek() {
                Some(ch) => ch,
                None => break,
            };
            if ch == ']' && !first {
                self.bump();
                break;
            }
            first = false;
            self.bump();
            let item = if ch == '\\' {
                match self.bump() {
                    Some('d') => ClassItem::Digit,
                    Some('D') => ClassItem::NotDigit,
                    Some('w') => ClassItem::Word,
                    Some('W') => ClassItem::NotWord,
                    Some('s') => ClassItem::Space,
                    Some('S') => ClassItem::NotSpace,
                    Some(other) => ClassItem::Char(other),
                    None => ClassItem::Char('\\'),
                }
            } else {
                ClassItem::Char(ch)
            };
            match item {
                ClassItem::Char(start)
                    if self.peek() == Some('-')
                        && self.chars.get(self.pos + 1).copied().is_some_and(|c| c != ']') =>
                {
                    self.bump(); // '-'
                    let end = self.bump().unwrap_or(start);
                    let end = if end == '\\' {
                        self.bump().unwrap_or(end)
                    } else {
                        end
                    };
                    items.push(ClassItem::Range(start, end));
                }
                other => items.push(other),
            }
        }
        Node::Class { negated, items }
    }
}

fn class_item_matches(item: &ClassItem, ch: char) -> bool {
    match item {
        ClassItem::Char(expected) => ch == *expected,
        ClassItem::Range(start, end) => *start <= ch && ch <= *end,
        ClassItem::Digit => ch.is_ascii_digit(),
        ClassItem::NotDigit => !ch.is_ascii_digit(),
        ClassItem::Word => ch.is_ascii_alphanumeric() || ch == '_',
        ClassItem::NotWord => !(ch.is_ascii_alphanumeric() || ch == '_'),
        ClassItem::Space => ch.is_whitespace(),
        ClassItem::NotSpace => !ch.is_whitespace(),
    }
}

fn class_matches(negated: bool, items: &[ClassItem], ch: char) -> bool {
    let any = items.iter().any(|item| class_item_matches(item, ch));
    if negated {
        !any
    } else {
        any
    }
}

fn push_unique(list: &mut Vec<usize>, value: usize) {
    if !list.contains(&value) {
        list.push(value);
    }
}

fn ends(node: &Node, chars: &[char], pos: usize) -> Vec<usize> {
    match node {
        Node::Empty => vec![pos],
        Node::Char(ch) => {
            if chars.get(pos) == Some(ch) {
                vec![pos + 1]
            } else {
                Vec::new()
            }
        }
        Node::Any => {
            if chars.get(pos).is_some_and(|ch| *ch != '\n') {
                vec![pos + 1]
            } else {
                Vec::new()
            }
        }
        Node::Class { negated, items } => {
            if let Some(ch) = chars.get(pos) {
                if class_matches(*negated, items, *ch) {
                    return vec![pos + 1];
                }
            }
            Vec::new()
        }
        Node::Start => {
            if pos == 0 {
                vec![pos]
            } else {
                Vec::new()
            }
        }
        Node::End => {
            if pos == chars.len() || (pos + 1 == chars.len() && chars.get(pos) == Some(&'\n')) {
                vec![pos]
            } else {
                Vec::new()
            }
        }
        Node::EndStrict => {
            if pos == chars.len() {
                vec![pos]
            } else {
                Vec::new()
            }
        }
        Node::Group(inner) => ends(inner, chars, pos),
        Node::Seq(items) => {
            let mut positions = vec![pos];
            for item in items {
                let mut next = Vec::new();
                for current in positions {
                    for end in ends(item, chars, current) {
                        push_unique(&mut next, end);
                    }
                }
                positions = next;
                if positions.is_empty() {
                    break;
                }
            }
            positions
        }
        Node::Alt(branches) => {
            let mut out = Vec::new();
            for branch in branches {
                for end in ends(branch, chars, pos) {
                    push_unique(&mut out, end);
                }
            }
            out
        }
        Node::Repeat { node, min, max } => {
            let mut results = Vec::new();
            let cap = match max {
                Some(m) => core::cmp::min(
                    *m,
                    min.saturating_add(chars.len()).saturating_add(2),
                ),
                None => min.saturating_add(chars.len()).saturating_add(2),
            };
            let mut current = vec![pos];
            for step in 0..=cap {
                if step >= *min {
                    for &p in &current {
                        push_unique(&mut results, p);
                    }
                }
                if current.is_empty() {
                    break;
                }
                if max.is_none() && step >= *min && step > 0 && current == vec![pos] {
                    // stabilized before/at min; further steps repeat the same set
                }
                let mut next = Vec::new();
                for &p in &current {
                    for q in ends(node, chars, p) {
                        push_unique(&mut next, q);
                    }
                }
                if next == current && max.is_none() && step >= *min {
                    break;
                }
                current = next;
            }
            results
        }
    }
}

/// Python `re.search(pattern, text) is not None` over the supported subset.
pub fn search(pattern: &str, text: &str) -> bool {
    let pattern_chars: Vec<char> = pattern.chars().collect();
    let parsed = Parser::new(&pattern_chars).parse();
    let chars: Vec<char> = text.chars().collect();
    for start in 0..=chars.len() {
        if !ends(&parsed, &chars, start).is_empty() {
            return true;
        }
    }
    false
}

/// Python `_IDENTIFIER.fullmatch(key)` for `[A-Za-z_$][A-Za-z0-9_$]*\Z`.
pub fn is_identifier(text: &str) -> bool {
    let mut chars = text.chars();
    let Some(first) = chars.next() else {
        return false;
    };
    if !(first.is_ascii_alphabetic() || first == '_' || first == '$') {
        return false;
    }
    chars.all(|ch| ch.is_ascii_alphanumeric() || ch == '_' || ch == '$')
}
