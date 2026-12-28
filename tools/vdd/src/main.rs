// SPDX-License-Identifier: GPL-3.0-or-later
// vdd — VeraDroid Unified Host Daemon (SSOT, bidirectional cmd.tok, poll/signal/4KB-cap)
//
// Milestone A security & SSOT design:
//   - All state-mutating operations (mode_fast/mode_clear/savertrans/nativepanel/quit_full/...)
//     are forwarded to cmd.sh via $X/ctl/cmd as the Single Source of Truth (SSOT).
//   - Bidirectional cmd.tok handling:
//       * Never inject host cmd.tok for an unauthenticated FIFO request (including quit_full).
//       * Preserve valid cmd.tok when forwarding an authenticated command to $X/ctl/cmd,
//         with a leading '\n' to prevent half-line FIFO poisoning.
//   - Bounded 4096-byte line reader + poll(500ms) + SIGTERM/SIGINT handler (no SA_RESTART).
//   - Monotonic Instant::now() touch age reset on (mtime_ns, ctime_ns) change.

mod earlyoom;
mod json;
mod tzdata;
mod verify;

use std::env;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::os::unix::io::AsRawFd;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const O_NONBLOCK: i32 = 0o4000;
const MAX_CMD_LINE_BYTES: usize = 4096;
const LMK_MINFREE_TARGET: &str = "2048,3072,4096,8192,14336,16384";
const LMK_ADJ_TARGET: &str = "0,100,200,300,900,906";

const SIGINT: i32 = 2;
const SIGTERM: i32 = 15;
const POLLIN: i16 = 0x0001;

#[repr(C)]
struct PollFd {
    fd: i32,
    events: i16,
    revents: i16,
}

#[repr(C)]
struct SigSet {
    val: [usize; 16],
}

#[repr(C)]
struct SigAction {
    sa_handler: usize,
    sa_flags: usize,
    sa_restorer: usize,
    sa_mask: SigSet,
}

extern "C" {
    fn poll(fds: *mut PollFd, nfds: usize, timeout: i32) -> i32;
    fn read(fd: i32, buf: *mut std::ffi::c_void, count: usize) -> isize;
    fn sigaction(signum: i32, act: *const SigAction, oldact: *mut SigAction) -> i32;
}

static STOP_REQUESTED: AtomicBool = AtomicBool::new(false);

extern "C" fn handle_signal(_sig: i32) {
    STOP_REQUESTED.store(true, Ordering::SeqCst);
}

fn install_signal_handlers() {
    let sa = SigAction {
        sa_handler: handle_signal as *const () as usize,
        sa_flags: 0, // SA_RESTART intentionally omitted so poll/read return EINTR promptly
        sa_restorer: 0,
        sa_mask: SigSet { val: [0; 16] },
    };
    unsafe {
        let _ = sigaction(SIGTERM, &sa, std::ptr::null_mut());
        let _ = sigaction(SIGINT, &sa, std::ptr::null_mut());
    }
}

struct Config {
    work_dir: PathBuf,
    kfb_dir: PathBuf,
    vd_dir: PathBuf,
    #[allow(dead_code)]
    sys_dir: PathBuf,
    single_app: String,
    cmd_fifo: PathBuf,
    epd_fifo: PathBuf,
    fallback_fifo: Option<PathBuf>,
    watchdog_sec: u64,
    panel_timeout_sec: u64,
    idle_freeze_sec: u64,
}

impl Config {
    fn from_args() -> Result<Self, String> {
        let mut work_dir = PathBuf::from("/dev/shm/veradroid-mini");
        let mut kfb_dir: Option<PathBuf> = None;
        let mut vd_dir = PathBuf::from("/mnt/base-us/veradroid-mini");
        let mut sys_dir = PathBuf::from("/mnt/base-us/system/veradroid-mini");
        let mut single_app = String::from("com.tencent.weread.eink");
        let mut cmd_fifo: Option<PathBuf> = None;
        let mut epd_fifo: Option<PathBuf> = None;
        let mut fallback_fifo: Option<PathBuf> = None;
        let mut watchdog_sec: u64 = 10;
        let mut panel_timeout_sec: u64 = 30;
        let mut idle_freeze_sec: u64 = 0;

        let args: Vec<String> = env::args().skip(1).collect();
        let mut i = 0;
        while i < args.len() {
            match args[i].as_str() {
                "--work-dir" if i + 1 < args.len() => {
                    i += 1;
                    work_dir = PathBuf::from(&args[i]);
                }
                "--kfb-dir" if i + 1 < args.len() => {
                    i += 1;
                    kfb_dir = Some(PathBuf::from(&args[i]));
                }
                "--vd-dir" if i + 1 < args.len() => {
                    i += 1;
                    vd_dir = PathBuf::from(&args[i]);
                }
                "--sys-dir" if i + 1 < args.len() => {
                    i += 1;
                    sys_dir = PathBuf::from(&args[i]);
                }
                "--single-app" if i + 1 < args.len() => {
                    i += 1;
                    single_app = args[i].clone();
                }
                "--cmd-fifo" if i + 1 < args.len() => {
                    i += 1;
                    cmd_fifo = Some(PathBuf::from(&args[i]));
                }
                "--epd-fifo" if i + 1 < args.len() => {
                    i += 1;
                    epd_fifo = Some(PathBuf::from(&args[i]));
                }
                "--fallback-fifo" if i + 1 < args.len() => {
                    i += 1;
                    fallback_fifo = Some(PathBuf::from(&args[i]));
                }
                "--watchdog-sec" if i + 1 < args.len() => {
                    i += 1;
                    if let Ok(v) = args[i].parse::<u64>() {
                        watchdog_sec = v.clamp(2, 120);
                    }
                }
                "--panel-timeout" if i + 1 < args.len() => {
                    i += 1;
                    if let Ok(v) = args[i].parse::<u64>() {
                        panel_timeout_sec = v.clamp(3, 120);
                    }
                }
                "--idle-freeze-sec" if i + 1 < args.len() => {
                    i += 1;
                    if let Ok(v) = args[i].parse::<u64>() {
                        idle_freeze_sec = v;
                    }
                }
                "-h" | "--help" => {
                    return Err(String::from(
                        "Usage: vdd [--work-dir DIR] [--kfb-dir DIR] [--vd-dir DIR] \
                         [--sys-dir DIR] [--single-app PKG] [--cmd-fifo FIFO] \
                         [--epd-fifo FIFO] [--fallback-fifo FIFO] [--watchdog-sec N] \
                         [--panel-timeout N] [--idle-freeze-sec N]",
                    ));
                }
                other => return Err(format!("vdd: unknown argument '{}'", other)),
            }
            i += 1;
        }

        let kfb = kfb_dir.unwrap_or_else(|| work_dir.join("kfb"));
        let cmd = cmd_fifo.unwrap_or_else(|| kfb.join("ctl/vdd.cmd"));
        let epd = epd_fifo.unwrap_or_else(|| kfb.join("epd.fifo"));

        Ok(Self {
            work_dir,
            kfb_dir: kfb,
            vd_dir,
            sys_dir,
            single_app,
            cmd_fifo: cmd,
            epd_fifo: epd,
            fallback_fifo,
            watchdog_sec,
            panel_timeout_sec,
            idle_freeze_sec,
        })
    }
}

struct TouchTracker {
    last_stamp: Option<(i64, i64, i64, i64)>, // (mtime, mtime_nsec, ctime, ctime_nsec)
    last_change: Option<Instant>,
}

impl TouchTracker {
    fn new() -> Self {
        Self {
            last_stamp: None,
            last_change: None,
        }
    }

    fn update_and_age_s(&mut self, stamp: Option<(i64, i64, i64, i64)>, now: Instant) -> u64 {
        match stamp {
            None => 0,
            Some(s) => {
                if self.last_stamp != Some(s) {
                    self.last_stamp = Some(s);
                    self.last_change = Some(now);
                    0
                } else {
                    self.last_change
                        .map(|t| now.saturating_duration_since(t).as_secs())
                        .unwrap_or(0)
                }
            }
        }
    }
}

struct WatchdogState {
    is_lowmem: bool,
    prev_net_bytes: u64,
    touch: TouchTracker,
    earlyoom: earlyoom::EarlyOomMonitor,
}

fn unix_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn file_stamp(path: &Path) -> Option<(i64, i64, i64, i64)> {
    let m = fs::metadata(path).ok()?;
    Some((m.mtime(), m.mtime_nsec(), m.ctime(), m.ctime_nsec()))
}

fn read_trimmed(path: &Path) -> Option<String> {
    fs::read_to_string(path)
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
}

fn ct_eq(a: &str, b: &str) -> bool {
    let ab = a.as_bytes();
    let bb = b.as_bytes();
    if ab.len() != bb.len() {
        return false;
    }
    let mut diff: u8 = 0;
    for i in 0..ab.len() {
        diff |= ab[i] ^ bb[i];
    }
    diff == 0
}

fn parse_cmd_auth<'a>(raw_trimmed: &'a str, expected_tok: Option<&str>) -> (bool, &'a str) {
    if let Some(tok) = expected_tok {
        if !tok.is_empty() {
            if let Some((first, rest)) = raw_trimmed.split_once(char::is_whitespace) {
                if ct_eq(first, tok) {
                    return (true, rest.trim_start());
                }
            } else if ct_eq(raw_trimmed, tok) {
                return (true, "");
            }
        }
    }
    (false, raw_trimmed)
}

fn tmp_path_for(path: &Path) -> PathBuf {
    let mut os = path.as_os_str().to_os_string();
    os.push(".vdd.tmp");
    PathBuf::from(os)
}

fn write_atomic(path: &Path, content: &str) {
    if let Ok(meta) = fs::symlink_metadata(path) {
        if meta.file_type().is_symlink() {
            return;
        }
    }
    let tmp = tmp_path_for(path);
    let _ = fs::remove_file(&tmp);
    let mut opts = OpenOptions::new();
    opts.write(true).create_new(true).mode(0o644);
    if let Ok(mut f) = opts.open(&tmp) {
        if f.write_all(content.as_bytes()).is_ok() {
            let _ = fs::rename(&tmp, path);
        } else {
            let _ = fs::remove_file(&tmp);
        }
    }
}

fn read_memtotal_kb() -> u64 {
    let Ok(content) = fs::read_to_string("/proc/meminfo") else {
        return 0;
    };
    for line in content.lines() {
        if let Some(rest) = line.strip_prefix("MemTotal:") {
            if let Some(tok) = rest.split_whitespace().next() {
                if let Ok(v) = tok.parse::<u64>() {
                    return v;
                }
            }
        }
    }
    0
}

fn read_net_bytes() -> u64 {
    let Ok(content) = fs::read_to_string("/proc/net/dev") else {
        return 0;
    };
    let mut total: u64 = 0;
    for line in content.lines().skip(2) {
        let Some((iface, rest)) = line.split_once(':') else {
            continue;
        };
        if iface.trim() == "lo" {
            continue;
        }
        let mut cols = rest.split_whitespace();
        let rx = cols.next().and_then(|s| s.parse::<u64>().ok()).unwrap_or(0);
        let tx = cols.nth(7).and_then(|s| s.parse::<u64>().ok()).unwrap_or(0);
        total = total.saturating_add(rx).saturating_add(tx);
    }
    total
}

fn write_fifo_nonblock(fifo: &Path, line: &str) -> bool {
    let mut opts = OpenOptions::new();
    opts.write(true).custom_flags(O_NONBLOCK);
    if let Ok(mut f) = opts.open(fifo) {
        let mut msg = String::with_capacity(line.len() + 2);
        msg.push('\n');
        msg.push_str(line);
        if !msg.ends_with('\n') {
            msg.push('\n');
        }
        return f.write_all(msg.as_bytes()).is_ok();
    }
    false
}

fn forward_to_fallback(cfg: &Config, cmd: &str, tok: Option<&str>) {
    let Some(ref fb) = cfg.fallback_fifo else {
        return;
    };
    if cmd.is_empty() {
        return;
    }
    if let Some(t) = tok {
        let line = format!("{} {}", t, cmd);
        let _ = write_fifo_nonblock(fb, &line);
    } else {
        let _ = write_fifo_nonblock(fb, cmd);
    }
}

fn detect_touch_dev() -> Option<String> {
    if let Ok(env_dev) = env::var("KFB_TOUCH") {
        if !env_dev.is_empty() && Path::new(&env_dev).exists() {
            return Some(env_dev);
        }
    }
    let content = fs::read_to_string("/proc/bus/input/devices").ok()?;
    let mut in_vd_touch = false;
    for line in content.lines() {
        if line.is_empty() {
            in_vd_touch = false;
            continue;
        }
        if line.starts_with("N: Name=\"veradroid-touch\"") {
            in_vd_touch = true;
        } else if in_vd_touch && line.starts_with("H: Handlers=") {
            for tok in line["H: Handlers=".len()..].split_whitespace() {
                if tok.starts_with("event") && tok[5..].bytes().all(|b| b.is_ascii_digit()) {
                    let dev = format!("/dev/input/{}", tok);
                    if Path::new(&dev).exists() {
                        return Some(dev);
                    }
                }
            }
        }
    }
    None
}

fn update_frontlight_sysfs(delta_sign: Option<i32>, absolute: Option<i32>) -> bool {
    let Ok(entries) = fs::read_dir("/sys/class/backlight") else {
        return false;
    };
    let mut dirs: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
    dirs.sort();
    for dir in dirs {
        let name = dir.file_name().and_then(|n| n.to_str()).unwrap_or("");
        if name.contains("warm") || name.contains("amber") {
            continue;
        }
        let max_p = dir.join("max_brightness");
        let cur_p = dir.join("brightness");
        let (Some(max_s), Some(cur_s)) = (read_trimmed(&max_p), read_trimmed(&cur_p)) else {
            continue;
        };
        let (Ok(max_v), Ok(cur_v)) = (max_s.parse::<i32>(), cur_s.parse::<i32>()) else {
            continue;
        };
        if max_v <= 0 {
            continue;
        }
        let next = if let Some(abs) = absolute {
            abs.clamp(0, max_v)
        } else if let Some(sign) = delta_sign {
            let step = (max_v / 12).max(1);
            (cur_v + sign * step).clamp(0, max_v)
        } else {
            cur_v
        };
        if fs::write(&cur_p, format!("{}\n", next)).is_ok() {
            return true;
        }
    }
    false
}

fn reap_child(slot: &Mutex<Option<Child>>) -> bool {
    let mut guard = match slot.lock() {
        Ok(g) => g,
        Err(_) => return false,
    };
    if let Some(ref mut ch) = *guard {
        match ch.try_wait() {
            Ok(None) => return true,
            _ => {
                *guard = None;
                return false;
            }
        }
    }
    false
}

fn kill_child(slot: &Mutex<Option<Child>>) {
    if let Ok(mut guard) = slot.lock() {
        if let Some(ref mut ch) = *guard {
            let _ = ch.kill();
            let _ = ch.wait();
        }
        *guard = None;
    }
}

fn spawn_vdminipanel(
    cfg: &Config,
    panel_child: &Mutex<Option<Child>>,
    statusbar_child: &Mutex<Option<Child>>,
    statusbar_only: bool,
    warm: bool,
) {
    let bin = cfg.vd_dir.join("bin/vdminipanel");
    if !bin.is_file() {
        return;
    }
    if statusbar_only {
        if reap_child(statusbar_child) {
            return;
        }
        let mut guard = match statusbar_child.lock() {
            Ok(g) => g,
            Err(_) => return,
        };
        if let Ok(child) = Command::new(&bin)
            .arg("statusbar")
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            *guard = Some(child);
        }
        return;
    }

    if reap_child(panel_child) {
        return;
    }
    let mut guard = match panel_child.lock() {
        Ok(g) => g,
        Err(_) => return,
    };

    let mut cmd = Command::new(&bin);
    cmd.arg("panel")
        .arg("--cmd-fifo")
        .arg(&cfg.cmd_fifo)
        .arg("--timeout")
        .arg(cfg.panel_timeout_sec.to_string())
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    if warm {
        cmd.arg("--warm");
    }
    if let Some(touch) = detect_touch_dev() {
        cmd.arg("--touch").arg(touch).arg("--require-grab");
    }
    if let Ok(child) = cmd.spawn() {
        *guard = Some(child);
    }
}

fn handle_cmd(
    cfg: &Config,
    panel_child: &Mutex<Option<Child>>,
    statusbar_child: &Mutex<Option<Child>>,
    raw_line: &str,
) {
    let trimmed = raw_line.trim();
    if trimmed.is_empty() || trimmed.len() > MAX_CMD_LINE_BYTES {
        return;
    }
    if trimmed.bytes().any(|b| b == 0 || b == b'\r' || b == b'\n') {
        return;
    }

    let expected_tok = read_trimmed(&cfg.work_dir.join("cmd.tok"));
    let (authenticated, line) = parse_cmd_auth(trimmed, expected_tok.as_deref());
    let fwd_tok = if authenticated {
        expected_tok.as_deref()
    } else {
        None
    };

    if line.is_empty() {
        return;
    }

    let mut parts = line.splitn(2, char::is_whitespace);
    let verb = parts.next().unwrap_or("");
    let arg = parts.next().map(|s| s.trim()).unwrap_or("");

    match verb {
        "panel" => {
            let warm = arg.split_whitespace().any(|w| w == "--warm");
            spawn_vdminipanel(cfg, panel_child, statusbar_child, false, warm);
        }
        "statusbar" => spawn_vdminipanel(cfg, panel_child, statusbar_child, true, false),
        "full" | "flash" | "clear" => {
            let _ = write_fifo_nonblock(&cfg.epd_fifo, "FULL");
        }
        "fl_up" => {
            if !update_frontlight_sysfs(Some(1), None) {
                forward_to_fallback(cfg, "fl_up", fwd_tok);
            }
        }
        "fl_down" => {
            if !update_frontlight_sysfs(Some(-1), None) {
                forward_to_fallback(cfg, "fl_down", fwd_tok);
            }
        }
        "fl_off" => {
            if !update_frontlight_sysfs(None, Some(0)) {
                forward_to_fallback(cfg, "fl_off", fwd_tok);
            }
        }
        "fl_set" => {
            if let Ok(v) = arg.parse::<i32>() {
                if !update_frontlight_sysfs(None, Some(v)) {
                    forward_to_fallback(cfg, line, fwd_tok);
                }
            } else {
                forward_to_fallback(cfg, line, fwd_tok);
            }
        }
        // SSOT: all state-mutating commands forward cleanly to cmd.sh, preserving auth state ONLY.
        "mode_fast" | "mode_clear" | "savertrans" | "nativepanel" | "quit_full" | "exit"
        | "panel_android" => {
            forward_to_fallback(cfg, line, fwd_tok);
        }
        "invert" if arg == "0" || arg == "1" => {
            let _ = write_fifo_nonblock(&cfg.epd_fifo, &format!("INVERT {}", arg));
            forward_to_fallback(cfg, line, fwd_tok);
        }
        "rotate" if arg == "0" || arg == "180" => {
            let _ = write_fifo_nonblock(&cfg.epd_fifo, &format!("ROT {}", arg));
            forward_to_fallback(cfg, line, fwd_tok);
        }
        _ => {
            forward_to_fallback(cfg, line, fwd_tok);
        }
    }
}

fn lmk_kernel_tune(cfg: &Config, is_lowmem: bool) -> u8 {
    if !is_lowmem {
        return 0;
    }
    let mf = Path::new("/sys/module/lowmemorykiller/parameters/minfree");
    let ad = Path::new("/sys/module/lowmemorykiller/parameters/adj");
    if !mf.exists() {
        return 0;
    }
    let state_path = cfg.work_dir.join("lmk.state");
    if !state_path.exists() {
        if let Some(cur_mf) = read_trimmed(mf) {
            let cur_ad = read_trimmed(ad).unwrap_or_default();
            let body = if cur_ad.is_empty() {
                format!("{}\n", cur_mf)
            } else {
                format!("{}\n{}\n", cur_mf, cur_ad)
            };
            write_atomic(&state_path, &body);
        }
    }
    if read_trimmed(mf).as_deref() == Some(LMK_MINFREE_TARGET) {
        return 1;
    }
    if fs::write(mf, format!("{}\n", LMK_MINFREE_TARGET)).is_ok() {
        if ad.exists() {
            let _ = fs::write(ad, format!("{}\n", LMK_ADJ_TARGET));
        }
        return 1;
    }
    0
}

fn protect_pid(pid: u32) -> bool {
    let oom_path = PathBuf::from(format!("/proc/{}/oom_score_adj", pid));
    let mut ok = false;
    if read_trimmed(&oom_path).as_deref() == Some("-500") {
        ok = true;
    } else if fs::write(&oom_path, "-500\n").is_ok() {
        ok = true;
    }
    let cg_dir = Path::new("/sys/fs/cgroup/memory/vdkeep");
    let cg_parent_swap = Path::new("/sys/fs/cgroup/memory/memory.swappiness");
    if cg_parent_swap.exists() && !cg_dir.exists() && fs::create_dir(cg_dir).is_ok() {
        let _ = fs::write(cg_dir.join("memory.swappiness"), "0\n");
        let _ = fs::write(cg_dir.join("memory.move_charge_at_immigrate"), "1\n");
    }
    let cg_procs = cg_dir.join("cgroup.procs");
    if cg_procs.exists() {
        let pid_s = pid.to_string();
        let already = fs::read_to_string(&cg_procs)
            .map(|c| c.lines().any(|l| l.trim() == pid_s))
            .unwrap_or(false);
        if !already {
            let _ = fs::write(&cg_procs, format!("{}\n", pid));
        }
    }
    ok
}

fn watchdog_tick(cfg: &Config, st: &mut WatchdogState) {
    let now = unix_secs();
    let container_alive = read_trimmed(&cfg.work_dir.join("pid"))
        .and_then(|s| s.parse::<u32>().ok())
        .map(|p| PathBuf::from(format!("/proc/{}", p)).exists())
        .unwrap_or(false);

    if cfg.work_dir.join("frozen").exists()
        || cfg.work_dir.join("saver_frozen").exists()
        || cfg.work_dir.join("idlefz").exists()
    {
        write_atomic(
            &cfg.work_dir.join("vdd.heartbeat"),
            &format!("ts={}\nalive={}\nfrozen=1\n", now, u8::from(container_alive)),
        );
        return;
    }

    let lmk_tuned = lmk_kernel_tune(cfg, st.is_lowmem);
    let seg_prefix = format!("{}:seg", cfg.single_app);

    let mut sys_srv_pid: Option<u32> = None;
    let mut app_pid: Option<u32> = None;
    let mut seg_pids: Vec<u32> = Vec::new();

    if let Ok(entries) = fs::read_dir("/proc") {
        for entry in entries.flatten() {
            let fname = entry.file_name();
            let Some(name_str) = fname.to_str() else {
                continue;
            };
            let Ok(pid) = name_str.parse::<u32>() else {
                continue;
            };
            let Ok(bytes) = fs::read(entry.path().join("cmdline")) else {
                continue;
            };
            if bytes.is_empty() {
                continue;
            }
            let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
            let Ok(proc_name) = std::str::from_utf8(&bytes[..end]) else {
                continue;
            };
            if proc_name == "system_server" {
                sys_srv_pid = Some(pid);
            } else if proc_name == cfg.single_app {
                app_pid = Some(pid);
            } else if proc_name == seg_prefix || proc_name.starts_with(&format!("{}:", cfg.single_app)) {
                seg_pids.push(pid);
            }
        }
    }

    let mut oom_pinned = 0u8;
    if let Some(pid) = app_pid {
        if protect_pid(pid) {
            oom_pinned = 1;
        }
    }
    for pid in &seg_pids {
        let _ = protect_pid(*pid);
    }

    let net_bytes = read_net_bytes();
    let net_delta = net_bytes.saturating_sub(st.prev_net_bytes);
    st.prev_net_bytes = net_bytes;

    let stamp = file_stamp(&cfg.kfb_dir.join("lasttouch"));
    let touch_age_s = st.touch.update_and_age_s(stamp, Instant::now());
    let idle_ready = if cfg.idle_freeze_sec > 0
        && touch_age_s >= cfg.idle_freeze_sec
        && net_delta < 4096
    {
        1u8
    } else {
        0u8
    };

    let oom_level = earlyoom::MemSnapshot::read()
        .map(|s| st.earlyoom.evaluate(s) as u8)
        .unwrap_or(0);
    let seg_first = seg_pids.first().copied().unwrap_or(0);
    let status = format!(
        "ts={}\ncontainer_alive={}\nsystem_server={}\nsingle_app={}\nseg_app={}\nseg_count={}\noom_pinned={}\nlmk_tuned={}\nearlyoom_level={}\nidle_net_bytes={}\nidle_net_delta={}\nidle_touch_age_s={}\nidle_ready={}\n",
        now,
        u8::from(container_alive),
        sys_srv_pid.map(|p| p.to_string()).unwrap_or_else(|| "0".into()),
        app_pid.map(|p| p.to_string()).unwrap_or_else(|| "0".into()),
        seg_first,
        seg_pids.len(),
        oom_pinned,
        lmk_tuned,
        oom_level,
        net_bytes,
        net_delta,
        touch_age_s,
        idle_ready,
    );
    write_atomic(&cfg.work_dir.join("vdd.status"), &status);
    write_atomic(
        &cfg.work_dir.join("vdd.heartbeat"),
        &format!("ts={}\nalive={}\nfrozen=0\n", now, u8::from(container_alive)),
    );
}

struct BoundedLineReader {
    buf: Vec<u8>,
    overflowing: bool,
}

impl BoundedLineReader {
    fn new() -> Self {
        Self {
            buf: Vec::with_capacity(256),
            overflowing: false,
        }
    }

    fn feed(&mut self, chunk: &[u8]) -> Vec<String> {
        let mut lines = Vec::new();
        for &b in chunk {
            if b == b'\n' {
                if !self.overflowing {
                    if let Ok(s) = std::str::from_utf8(&self.buf) {
                        lines.push(s.to_string());
                    }
                }
                self.buf.clear();
                self.overflowing = false;
            } else if !self.overflowing {
                if self.buf.len() < MAX_CMD_LINE_BYTES {
                    self.buf.push(b);
                } else {
                    self.buf.clear();
                    self.overflowing = true;
                }
            }
        }
        lines
    }
}

fn main() {
    let raw_args: Vec<String> = env::args().skip(1).collect();
    if let Some(sub) = raw_args.first().map(|s| s.as_str()) {
        match sub {
            "verify" => std::process::exit(verify::run_cli(&raw_args[1..])),
            "json-get" => std::process::exit(json::run_cli(&raw_args[1..])),
            "tz-lookup" => std::process::exit(tzdata::run_cli(&raw_args[1..])),
            _ => {}
        }
    }

    install_signal_handlers();

    let cfg = match Config::from_args() {
        Ok(c) => Arc::new(c),
        Err(msg) => {
            eprintln!("{}", msg);
            std::process::exit(if msg.starts_with("Usage:") { 0 } else { 2 });
        }
    };

    let running = Arc::new(AtomicBool::new(true));
    let panel_child = Arc::new(Mutex::new(None::<Child>));
    let statusbar_child = Arc::new(Mutex::new(None::<Child>));

    let wd_cfg = Arc::clone(&cfg);
    let wd_run = Arc::clone(&running);
    let wd_panel = Arc::clone(&panel_child);
    let wd_sb = Arc::clone(&statusbar_child);
    let wd_handle = thread::spawn(move || {
        let mut st = WatchdogState {
            is_lowmem: {
                let mt = read_memtotal_kb();
                mt > 0 && mt < 700_000
            },
            prev_net_bytes: read_net_bytes(),
            touch: TouchTracker::new(),
            earlyoom: earlyoom::EarlyOomMonitor::new(),
        };
        while wd_run.load(Ordering::Relaxed) && !STOP_REQUESTED.load(Ordering::Relaxed) {
            reap_child(&wd_panel);
            reap_child(&wd_sb);
            watchdog_tick(&wd_cfg, &mut st);
            for _ in 0..(wd_cfg.watchdog_sec * 2) {
                if !wd_run.load(Ordering::Relaxed) || STOP_REQUESTED.load(Ordering::Relaxed) {
                    break;
                }
                thread::sleep(Duration::from_millis(500));
            }
        }
    });

    let mut line_reader = BoundedLineReader::new();
    let mut raw_buf = [0u8; 512];

    while !STOP_REQUESTED.load(Ordering::Relaxed) {
        let file = match OpenOptions::new()
            .read(true)
            .write(true)
            .custom_flags(O_NONBLOCK)
            .open(&cfg.cmd_fifo)
        {
            Ok(f) => f,
            Err(_) => {
                thread::sleep(Duration::from_millis(500));
                continue;
            }
        };
        let fd = file.as_raw_fd();
        while !STOP_REQUESTED.load(Ordering::Relaxed) {
            let mut pfd = PollFd {
                fd,
                events: POLLIN,
                revents: 0,
            };
            let pr = unsafe { poll(&mut pfd, 1, 500) };
            if pr < 0 {
                break;
            }
            if pr == 0 {
                continue;
            }
            if (pfd.revents & POLLIN) != 0 {
                let n = unsafe { read(fd, raw_buf.as_mut_ptr() as *mut std::ffi::c_void, raw_buf.len()) };
                if n > 0 {
                    for line in line_reader.feed(&raw_buf[..n as usize]) {
                        handle_cmd(&cfg, &panel_child, &statusbar_child, &line);
                    }
                } else if n == 0 {
                    break;
                }
            }
        }
    }

    running.store(false, Ordering::SeqCst);
    kill_child(&panel_child);
    kill_child(&statusbar_child);
    let _ = wd_handle.join();
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_ct_eq() {
        assert!(ct_eq("abcdef1234", "abcdef1234"));
        assert!(!ct_eq("abcdef1234", "abcdef1235"));
        assert!(!ct_eq("abc", "abcd"));
    }

    #[test]
    fn test_bidirectional_cmd_auth() {
        let tok = "deadbeef01234567";
        // Unauthenticated quit_full must NOT become authenticated
        let (auth, cmd) = parse_cmd_auth("quit_full", Some(tok));
        assert!(!auth);
        assert_eq!(cmd, "quit_full");

        // Wrong token must NOT authenticate
        let (auth, cmd) = parse_cmd_auth("wrongtok quit_full", Some(tok));
        assert!(!auth);
        assert_eq!(cmd, "wrongtok quit_full");

        // Valid token MUST stay authenticated and strip only token prefix
        let (auth, cmd) = parse_cmd_auth("deadbeef01234567 quit_full", Some(tok));
        assert!(auth);
        assert_eq!(cmd, "quit_full");

        // No expected token configured -> never authenticated
        let (auth, cmd) = parse_cmd_auth("deadbeef01234567 exit", None);
        assert!(!auth);
        assert_eq!(cmd, "deadbeef01234567 exit");
    }

    #[test]
    fn test_bounded_line_reader_drops_oversized() {
        let mut r = BoundedLineReader::new();
        let big = vec![b'A'; MAX_CMD_LINE_BYTES + 100];
        assert!(r.feed(&big).is_empty());
        assert!(r.feed(b"tail\n").is_empty());
        // Next normal line works cleanly
        assert_eq!(r.feed(b"clear\n"), vec!["clear".to_string()]);
    }

    #[test]
    fn test_tmp_path_no_collision() {
        let s = tmp_path_for(Path::new("/dev/shm/vdd.status"));
        let h = tmp_path_for(Path::new("/dev/shm/vdd.heartbeat"));
        assert_ne!(s, h);
        assert_eq!(s, PathBuf::from("/dev/shm/vdd.status.vdd.tmp"));
        assert_eq!(h, PathBuf::from("/dev/shm/vdd.heartbeat.vdd.tmp"));
    }

    #[test]
    fn test_touch_tracker_monotonic_reset() {
        let mut tt = TouchTracker::new();
        let t0 = Instant::now();
        assert_eq!(tt.update_and_age_s(None, t0), 0);
        assert_eq!(tt.update_and_age_s(Some((100, 0, 100, 0)), t0), 0);
        assert_eq!(
            tt.update_and_age_s(Some((100, 0, 100, 0)), t0 + Duration::from_secs(7)),
            7
        );
        // Stamp changed -> age resets to 0 even if wall clock went backward
        assert_eq!(
            tt.update_and_age_s(Some((50, 1, 50, 1)), t0 + Duration::from_secs(8)),
            0
        );
    }

    #[test]
    fn test_handle_cmd_unauth_quit_full_does_not_inject_tok() {
        let dir = env::temp_dir().join(format!("vdd-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let tok_path = dir.join("cmd.tok");
        fs::write(&tok_path, "secret123456\n").unwrap();
        let fb = dir.join("fallback.log");
        // Use a regular file? write_fifo_nonblock writes to regular file too for test verification
        fs::write(&fb, "").unwrap();
        let cfg = Config {
            work_dir: dir.clone(),
            kfb_dir: dir.clone(),
            vd_dir: dir.clone(),
            sys_dir: dir.clone(),
            single_app: "com.tencent.weread.eink".into(),
            cmd_fifo: dir.join("vdd.cmd"),
            epd_fifo: dir.join("epd.fifo"),
            fallback_fifo: Some(fb.clone()),
            watchdog_sec: 10,
            panel_timeout_sec: 30,
            idle_freeze_sec: 0,
        };
        let p = Mutex::new(None);
        let s = Mutex::new(None);
        handle_cmd(&cfg, &p, &s, "quit_full");
        let got = fs::read_to_string(&fb).unwrap();
        assert!(!got.contains("secret123456"), "unauthenticated quit_full leaked cmd.tok: {}", got);
        assert!(got.contains("quit_full"));

        fs::write(&fb, "").unwrap();
        handle_cmd(&cfg, &p, &s, "secret123456 quit_full");
        let got2 = fs::read_to_string(&fb).unwrap();
        assert!(got2.contains("secret123456 quit_full"), "authenticated quit_full lost cmd.tok: {}", got2);
        let _ = fs::remove_dir_all(&dir);
    }
}
