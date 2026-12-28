// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-dependency JSON scalar lookup (`vdd json-get <file> <dotted.key>`).
// Handles strings with escapes, integers, floats, booleans, null, minified JSON, and nested objects.

use std::fs;

struct Parser<'a> {
    s: &'a [u8],
    pos: usize,
}

impl<'a> Parser<'a> {
    fn new(input: &'a str) -> Self {
        Self {
            s: input.as_bytes(),
            pos: 0,
        }
    }

    fn skip_ws(&mut self) {
        while self.pos < self.s.len() {
            match self.s[self.pos] {
                b' ' | b'\t' | b'\r' | b'\n' => self.pos += 1,
                _ => break,
            }
        }
    }

    fn peek(&self) -> Option<u8> {
        self.s.get(self.pos).copied()
    }

    fn read_string(&mut self) -> Option<String> {
        if self.peek() != Some(b'"') {
            return None;
        }
        self.pos += 1;
        let mut out = String::new();
        while self.pos < self.s.len() {
            let b = self.s[self.pos];
            self.pos += 1;
            if b == b'"' {
                return Some(out);
            }
            if b == b'\\' {
                if self.pos >= self.s.len() {
                    return None;
                }
                let esc = self.s[self.pos];
                self.pos += 1;
                match esc {
                    b'"' => out.push('"'),
                    b'\\' => out.push('\\'),
                    b'/' => out.push('/'),
                    b'n' => out.push('\n'),
                    b'r' => out.push('\r'),
                    b't' => out.push('\t'),
                    b'b' => out.push('\x08'),
                    b'f' => out.push('\x0c'),
                    b'u' => {
                        if self.pos + 4 > self.s.len() {
                            return None;
                        }
                        let hex = std::str::from_utf8(&self.s[self.pos..self.pos + 4]).ok()?;
                        let code = u16::from_str_radix(hex, 16).ok()?;
                        self.pos += 4;
                        if let Some(ch) = char::from_u32(code as u32) {
                            out.push(ch);
                        }
                    }
                    other => out.push(other as char),
                }
            } else {
                // Collect UTF-8 byte sequence safely
                let start = self.pos - 1;
                if b < 0x80 {
                    out.push(b as char);
                } else {
                    let width = if b & 0xE0 == 0xC0 {
                        2
                    } else if b & 0xF0 == 0xE0 {
                        3
                    } else if b & 0xF8 == 0xF0 {
                        4
                    } else {
                        return None;
                    };
                    let end = (start + width).min(self.s.len());
                    let chunk = std::str::from_utf8(&self.s[start..end]).ok()?;
                    out.push_str(chunk);
                    self.pos = end;
                }
            }
        }
        None
    }

    fn read_scalar_raw(&mut self) -> Option<String> {
        self.skip_ws();
        match self.peek()? {
            b'"' => self.read_string(),
            b'{' | b'[' => None,
            _ => {
                let start = self.pos;
                while self.pos < self.s.len() {
                    match self.s[self.pos] {
                        b',' | b'}' | b']' | b' ' | b'\t' | b'\r' | b'\n' => break,
                        _ => self.pos += 1,
                    }
                }
                let raw = std::str::from_utf8(&self.s[start..self.pos]).ok()?;
                if raw == "null" || raw.is_empty() {
                    None
                } else {
                    Some(raw.to_string())
                }
            }
        }
    }

    fn skip_value(&mut self) -> Option<()> {
        self.skip_ws();
        match self.peek()? {
            b'"' => {
                self.read_string()?;
                Some(())
            }
            b'{' => {
                self.pos += 1;
                self.skip_ws();
                if self.peek() == Some(b'}') {
                    self.pos += 1;
                    return Some(());
                }
                loop {
                    self.skip_ws();
                    self.read_string()?;
                    self.skip_ws();
                    if self.peek() != Some(b':') {
                        return None;
                    }
                    self.pos += 1;
                    self.skip_value()?;
                    self.skip_ws();
                    match self.peek()? {
                        b',' => self.pos += 1,
                        b'}' => {
                            self.pos += 1;
                            return Some(());
                        }
                        _ => return None,
                    }
                }
            }
            b'[' => {
                self.pos += 1;
                self.skip_ws();
                if self.peek() == Some(b']') {
                    self.pos += 1;
                    return Some(());
                }
                loop {
                    self.skip_value()?;
                    self.skip_ws();
                    match self.peek()? {
                        b',' => self.pos += 1,
                        b']' => {
                            self.pos += 1;
                            return Some(());
                        }
                        _ => return None,
                    }
                }
            }
            _ => {
                while self.pos < self.s.len() {
                    match self.s[self.pos] {
                        b',' | b'}' | b']' | b' ' | b'\t' | b'\r' | b'\n' => break,
                        _ => self.pos += 1,
                    }
                }
                Some(())
            }
        }
    }

    fn lookup(&mut self, parts: &[&str]) -> Option<String> {
        if parts.is_empty() {
            return None;
        }
        self.skip_ws();
        if self.peek() != Some(b'{') {
            return None;
        }
        self.pos += 1;
        self.skip_ws();
        if self.peek() == Some(b'}') {
            return None;
        }
        loop {
            self.skip_ws();
            let k = self.read_string()?;
            self.skip_ws();
            if self.peek() != Some(b':') {
                return None;
            }
            self.pos += 1;
            self.skip_ws();
            if k == parts[0] {
                if parts.len() == 1 {
                    return self.read_scalar_raw();
                } else {
                    return self.lookup(&parts[1..]);
                }
            }
            self.skip_value()?;
            self.skip_ws();
            match self.peek()? {
                b',' => self.pos += 1,
                b'}' => return None,
                _ => return None,
            }
        }
    }
}

pub fn json_get(input: &str, dotted_key: &str) -> Option<String> {
    let parts: Vec<&str> = dotted_key.split('.').filter(|p| !p.is_empty()).collect();
    if parts.is_empty() {
        return None;
    }
    let mut p = Parser::new(input);
    p.lookup(&parts)
}

pub fn run_cli(args: &[String]) -> i32 {
    if args.len() != 2 {
        eprintln!("Usage: vdd json-get <file> <dotted.key>");
        return 2;
    }
    let Ok(content) = fs::read_to_string(&args[0]) else {
        return 1;
    };
    match json_get(&content, &args[1]) {
        Some(v) => {
            println!("{}", v);
            0
        }
        None => 1,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_json_get_scalars_and_nested() {
        let j = r#"{"ver":"0.4.60","boot_size":14231,"ok":true,"empty":null,"note":"a \"b\"\nc","fam":{"url":"https://x.y/z","n":7}}"#;
        assert_eq!(json_get(j, "ver").as_deref(), Some("0.4.60"));
        assert_eq!(json_get(j, "boot_size").as_deref(), Some("14231"));
        assert_eq!(json_get(j, "ok").as_deref(), Some("true"));
        assert_eq!(json_get(j, "empty"), None);
        assert_eq!(json_get(j, "note").as_deref(), Some("a \"b\"\nc"));
        assert_eq!(json_get(j, "fam.url").as_deref(), Some("https://x.y/z"));
        assert_eq!(json_get(j, "fam.n").as_deref(), Some("7"));
        assert_eq!(json_get(j, "fam.missing"), None);
    }
}
