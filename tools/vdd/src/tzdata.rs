// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-fork Android tzdata lookup (`vdd tz-lookup <tzdata_file> <posix_rule>`).
// Parses the 24-byte header + 52-byte index entries directly without shelling out to dd/od/awk.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;

fn read_be_u32(b: &[u8]) -> u32 {
    u32::from_be_bytes([b[0], b[1], b[2], b[3]])
}

pub fn lookup_rule(tzdata_path: &Path, want_rule: &str) -> Option<String> {
    let want = want_rule.trim();
    if want.is_empty() {
        return None;
    }
    let mut f = File::open(tzdata_path).ok()?;
    let mut hdr = [0u8; 24];
    f.read_exact(&mut hdr).ok()?;
    if !hdr.starts_with(b"tzdata") {
        return None;
    }
    let index_off = read_be_u32(&hdr[12..16]) as u64;
    let data_off = read_be_u32(&hdr[16..20]) as u64;
    if data_off <= index_off {
        return None;
    }
    let entry_count = ((data_off - index_off) / 52) as usize;
    if entry_count == 0 || entry_count > 2000 {
        return None;
    }

    f.seek(SeekFrom::Start(index_off)).ok()?;
    let mut idx_buf = vec![0u8; entry_count * 52];
    f.read_exact(&mut idx_buf).ok()?;

    let mut tail_buf = [0u8; 128];
    for i in 0..entry_count {
        let e = &idx_buf[i * 52..(i + 1) * 52];
        let name_end = e[..40].iter().position(|&b| b == 0).unwrap_or(40);
        let name = std::str::from_utf8(&e[..name_end]).ok()?;
        let off = read_be_u32(&e[40..44]) as u64;
        let len = read_be_u32(&e[44..48]) as u64;
        if len < 44 {
            continue;
        }
        let read_len = (len.min(128)) as usize;
        let start = data_off + off + len - read_len as u64;
        if f.seek(SeekFrom::Start(start)).is_err() {
            continue;
        }
        if f.read_exact(&mut tail_buf[..read_len]).is_err() {
            continue;
        }
        // Extract trailing non-empty POSIX TZ rule between '\n' delimiters (TZif v2+)
        let slice = &tail_buf[..read_len];
        let mut trimmed_end = slice.len();
        while trimmed_end > 0 && (slice[trimmed_end - 1] == b'\n' || slice[trimmed_end - 1] == 0) {
            trimmed_end -= 1;
        }
        let sub = &slice[..trimmed_end];
        if let Some(nl) = sub.iter().rposition(|&b| b == b'\n' || b == 0) {
            if let Ok(rule) = std::str::from_utf8(&sub[nl + 1..]) {
                if rule == want {
                    return Some(name.to_string());
                }
            }
        }
    }
    None
}

pub fn run_cli(args: &[String]) -> i32 {
    if args.len() != 2 {
        eprintln!("Usage: vdd tz-lookup <tzdata_file> <posix_rule>");
        return 2;
    }
    match lookup_rule(Path::new(&args[0]), &args[1]) {
        Some(tz) => {
            println!("{}", tz);
            0
        }
        None => 1,
    }
}
