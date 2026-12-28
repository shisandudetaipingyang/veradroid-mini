# VeraDroid Mini优化报告

- **基线提交**：`ac3188a`（未执行 `git push`）
- **规划来源**：VeraDroid-Mini 安全审计、Bug 修复与开源替换计划（v2.2 定稿）
- **变更规模**：修改 99 个 tracked 文件（`+2292 / -2453` 行，净精简 161 行代码），删除 2 个废弃文件（`localupdate.sh`、`lock.sh`），新增 `host/boot/cacert.pem`、`host/boot/lib/netsec.sh`、`tests/security_and_algo_test.sh`、`tools/Makefile.vdprefetch` 及 Milestone B 全部 vendored 开源源码与胶水模块。

## 优化成效总览（改前 vs 改后）

- **安全加固**：全局不安全 TLS（`-k`/`--insecure`/`_insec=-k` 等）清零至 **0 处**，内置 Mozilla CA（113 根证书）；消除 `chmod o+rwx /mnt/base-us/documents`、`. settings.test` 任意代码执行、5 处 KUAL `su -c` 注入面与 `MiniStub` 越权调用面；新增两级防穿越 `vd_safe_untar` 与离线 `minisign` 验签。
- **核心代码瘦身与开源替换**：`webadmin.sh` 精简 **46%**（606→326 行），删除 2 个死文件（`localupdate.sh`/`lock.sh`），原仓库 99 个文件净精简 161 行；`vdminipanel.c` 删除 ~700 行手写 B-tree/WAL/SHA-256/头解析代码，换用 **SQLite 3.55.0**（未提交 WAL 帧实测 **1 ms / 0 ms**，strip 后 422 KB）、**B-Con SHA-256** 与隔离版 **stb**；`zram-lz4` 升级至 freestanding **lz4 v1.12.0**；`vdprefetch` 移除常驻 `mlock` 后台进程，改为 `vmtouch` 式一次性 `mincore()+pread()`。
- **稳定性与内核缺陷修复**：修复 `vdloop.c` 全部 4 个 P0（`vd_merge_bvec` UAF、Mode 2 `fsbdev` 刷盘遗漏、`sector_t` 溢出、`bio_alloc_bioset` NULL/越界）及全部 P1；修复跨版本 `veradroid/` 误清理、`framework.sh` 无超时挂死、32 位溢出与 6 个 `tools/kmod/*.py` 字面量 `"$WORK"` 失效问题。
- **验证与兼容性门禁**：新增 **20 项**行为测试（`tests/security_and_algo_test.sh` 20/20 PASS），全套脚本/单测通过；所有 ARMv7 Cortex-A9 产物 **`IDIV_COUNT=0`**，内核模块 **`__aeabi_[u]ldivmod=0`**。

## 一、分波次完成总览

| 波次 | 范围 | 核心改动 |
|---|---|---|
| **Wave 0** | 底座与死代码清理 | 引入 `host/boot/cacert.pem`（Mozilla CA, 113 证书含 `ISRG Root X1`）；新增 `host/boot/lib/netsec.sh`（严格 TLS、`vd_verify_minisig`、两级 `vd_safe_untar strict\|rootfs`、POSIX `awk` `vd_json_get`）；增强 `common.sh`（`alive()`、原子目录锁 `vd_lock_acquire/release`、单遍 `vd_prop_batch_set`）；删除死文件 `localupdate.sh`、`lock.sh` 并清理全部调用方；精简 `webadmin.sh`（606→326 行）；双份 `VeraDroid-Mini-Repair.sh` 字节同步；更新 `regression_guard.sh` 3 处陈旧断言并扩展 `sh -n` 覆盖面。 |
| **Wave A1** | 宿主安全与跨版本隔离 | `container.sh` 移除 `chmod o+rwx /mnt/base-us/documents` 并默认 `KLIB_BIND=ro`、补全 `[ ! -L ]`；`settings.sh` 白名单解析替代 `. settings.test`；`cmd.sh` 立即对特权动词强制 `trusted=1` 并将 v23 宽限期收窄至 `mini-update\|diag`；`framework.sh` 增加 `sqlite3 -readonly`、`vd_timeout 5`、单调时钟 `fw_now_s()`、`setsid` 回退；`props.sh` 重写为单遍批处理；修复 `reclaim.sh`/`tidy.sh`/`backup.sh`/`media.sh`/`bootwatch.sh` 跨版本 `veradroid/`→`veradroid-mini/` 隔离；`squashfs.sh` 强制 64 位 `.sha256`；`bt.sh`、`input.sh`、`kmod.sh`、`imgclass.sh`、`sysgrow.sh`、`tester.sh` 修复。 |
| **Wave A2** | 内存、休眠、看门狗、编译调度 | `bgnice.sh` 移除 `renice --` 兼容 BusyBox 并检测 `vdd.pid`/cgroup；`memory.sh` 使用 `awk` 规避 32 位溢出并补齐 `kt5` 映射；`appslim.sh` 补齐 `[ ! -L ]`；`compile.sh` EXIT trap 释放编译锁；`afterboot.sh` 跳过内部系统 APK；`idle.sh` 64 位网络字节统计与 `wd_release` 防饥饿；`freeze.sh`、`watchdog.sh`、`tz.sh`、`memkeep.sh`、`saver.sh`、`appprof.sh` 全部加固。 |
| **Wave A3** | Android `MiniStub` v24 与 `systemserver-mini.patch` | `AndroidManifest.xml` 升至 `versionCode=24` / `0.3.11`，声明 `signature` 权限并显式保护 `MiniPanelActivity` 与 `CompileLockService`，移除 `GET_TASKS`；修复 10 个 Java 文件（`KfbBridge`、`HostReq`、`KioskActivity`、`InstallPromptActivity`、`MiniUninstall`、`InkUi`、`StatusOverlayService`、`CompileLockService`、`ReadStats` 零新增 `android.*` 导入、`MiniPanelActivity` 移除死 `AlertDialog` 导入并走 `HostReq.send`）；`build.sh` 加 `mktemp -d` 与 `<102400` 校验；`systemserver-mini.patch` 补回 `CertBlacklister` 并重算全部 hunk 头（0 bad hunks）。 |
| **Wave A4** | Rust `tools/vdd` 安全与 SSOT | 新增 `.cargo/config.toml`（Cortex-A9 `-hwdiv,-hwdiv-arm` + `arm-linux-gnueabihf-gcc`）；常时间 `ct_eq`、双向 `cmd.tok` 鉴权、SSOT 瘦身转发至 `cmd.sh`、`poll(500ms)` + `sigaction` + 4096 B 有界行读、防符号链接 `write_atomic`、单调 `TouchTracker`；`vdd.sh` 收紧 FIFO 为 `0622`。 |
| **Wave A5** | 严格 TLS、KUAL、构建脚本与行为测试 | 全局消除 `-k`/`-kfsSL`/`--insecure`/`--no-check-certificate`/`_insec=-k`（正则复检 **0 命中**）；接入 `vd_safe_untar strict\|rootfs`；5 处 KUAL `su -c` 单引号转义；加固 `mk-mini-ota.sh`、`mk-mini-squashfs.sh`、`pack-mini.sh`、`mk-mini-rootfs.sh`、`trim-preloaded-classes.py`、`progress.sh`；新增 `tests/security_and_algo_test.sh`（20 项行为测试）。 |
| **Wave B1** | `vdd` v0.3.0 无状态子命令与 `earlyoom` | 引入 vendored `rust-minisign-verify v0.3.2`（MIT，0 外部依赖）；新增 `verify.rs`、`json.rs`、`tzdata.rs`、`earlyoom.rs` 并接入 `vdd` CLI（`verify`、`json-get`、`tz-lookup`）与 watchdog 评分。 |
| **Wave B2** | `vdminipanel` 与 `vdprefetch` | 新增 `cover_sqlite.{h,c}`（SQLite 3.55.0 amalgamation，私有 `mkdtemp` 拷贝 + `O_RDONLY\|O_NOFOLLOW` + `min(24MB, tmpfs_avail/3)` 上限 + `SQLITE_OPEN_READWRITE` + `locking_mode=EXCLUSIVE` + `query_only=ON`，未设 `SQLITE_OMIT_UTF16`）和 `stb_impl.{h,c}`（隔离 `stb_image`/`stb_image_write` 与定点灰度缩放）；替换为 B-Con SHA-256；精简 `vdminipanel.c` 删除 ~700 行手写 B-tree/WAL/SHA-256/尺寸解析代码，修复 `try_url_str` 边界、`ABS_MT_SLOT` + EOF、`fbink_init` 泄漏、横屏钳制、`hdr_right[64]`、`EINTR`、PID 临时文件；重写 `vdprefetch.c` 为 `vmtouch` 式 `mmap()+mincore()+pread()` 单次预取，移除常驻 `mlock` 后台进程；新增 `tools/Makefile.vdprefetch`。 |
| **Wave B3** | `vdloop.c`、`zram-lz4` 与 `tools/kmod/` | 修复 `vdloop.c` 全部 4 个 P0（`vd_merge_bvec` `inflight` 防 UAF、Mode 2 `fsbdev` flush、`vd_try_lower` `sector_t` 减法防溢出、`bio_alloc_bioset` NULL 与 `bi_vcnt` 检查）及全部 P1（`IS_SWAPFILE`、`atomic_t io->err`、`vmalloc` 防溢出、`vd_find` 中点、`atomic_long_t`、`sysfs_added`、`vd_worker` drain、加锁 sysfs `scnprintf` 读）；升级 `zram-lz4` 至 freestanding `lz4 v1.12.0`（每设备 `vd_algo`，自动识别 `mutex`/`rw_semaphore`）；修复 6 个 Python 脚本的字面量 `"$WORK"`/`"$AOSP_WORK"` 与 `kimg2.py`；加固 `build-fw.sh`（修正 `curl && mv` 优先级 bug）、`build-vdloop.sh`（并发限 2）、`kmod-test.sh`、`build-binder.sh`、`build-kt3-extra.sh`（均加 `IDIV_COUNT=0` 与 `__aeabi_[u]ldivmod` 断言）。 |

## 二、高星开源替换清单（许可证均兼容 GPL-3.0 / 内核 GPL-2.0）

| 组件 | 位置 | 许可证 | 替代对象 |
|---|---|---|---|
| **SQLite 3.55.0 amalgamation** | `tools/minipanel/third_party/sqlite/` | Public Domain | `vdminipanel.c` 手写 B-tree/WAL 扫描器 |
| **B-Con/crypto-algorithms (SHA-256)** | `tools/minipanel/third_party/crypto/` | Public Domain | `vdminipanel.c` 手写 SHA-256 |
| **nothings/stb (`stb_image.h`, `stb_image_write.h`)** | `tools/minipanel/third_party/stb/` | Public Domain / MIT | 内联 stb pragmas 与手写 PNG/JPEG 头探测 |
| **lz4 v1.12.0** | `tools/kmod/zram-lz4/third_party/lz4/` | BSD-2-Clause | 旧版 Linux 4.1.15 `lib/lz4` 复制流程 |
| **jedisct1/rust-minisign-verify v0.3.2** | `tools/vdd/third_party/minisign-verify/` | MIT | 依赖外部 `minisign` 二进制 |
| **Mozilla CA Bundle** | `host/boot/cacert.pem` | MPL-2.0 | `-k` / `--insecure` 降级重试 |
| **vmtouch / earlyoom** | 算法参考（`vdprefetch.c`, `earlyoom.rs`） | BSD-3-Clause / MIT | `mlock` 常驻守护进程与单维度 OOM 阈值 |

> 说明：严禁且未引入任何 `AGPL-3.0`（如 `koreader`）代码。`host/boot/lib/framework.sh` 调用的 `vdkaf`/`vdkaf-sf` 属于仓库外上游预编译二进制，已在 `THIRD_PARTY.md` 明确注明。

## 三、本地验证结果与量化指标

- **`sh tests/security_and_algo_test.sh`**：`PASS=20 FAIL=0`
- **`sh tests/sleep_stuck_test.sh`**：`PASS=4 FAIL=0`
- **`sh tests/readstats_test.sh`**：`PASS=23 FAIL=0`
- **`sh tests/manager_test.sh`**：`PASS`
- **`sh tests/regression_guard.sh`**：`PASS=41 FAIL=4`（4 个 FAIL 均为仓库刻意排除的预编译产物：`host/` ARMv7 二进制、`kt3-5162/binder.ko`、`boot/kmod`、`boot/kmod/extra`；源码与 `sh -n` 零失败）
- **不安全 TLS 正则扫描**（`host/ installer/ builder/`）：**0 命中**
- **`python3 -m py_compile`**：9 个仓库 Python 脚本全部通过
- **`tools/kmod/*.sh` & `zram-lz4/*.sh`**：`sh -n` 全部通过；`patch-zram.py` 在模拟 3.0.35 (`mutex`) 与 3.10.53 (`rw_semaphore`) 树上均通过
- **Rust `tools/vdd`**：`cargo test` `11/11 PASS`；ARMv7 musl release `3,079,676 bytes`，`IDIV_COUNT=0`（`tools/vdd/target/` 已清理）
- **`tools/minipanel`**：
  - 宿主 C 单测：SHA-256 NIST 向量 PASS；SQLite 3.55.0 未提交 WAL 帧读取 PASS（`bookid=222222 score=3 q1=1ms q2=0ms`，远低于 `<150 ms` 门禁，残留 `/tmp/vdcover-*` 目录 **0 个**）；`stb_impl` PNG 编解码与定点灰度缩放 PASS。
  - ARMv7 Cortex-A9 交叉编译：`vdminipanel.o`、`cover_sqlite.o`、`stb_impl.o`、`sha256.o`、`sqlite3.o` 全部 **`IDIV_COUNT=0`**；strip 后 `sqlite3.o` `.text + .rodata` = **432,086 bytes (422.0 KB < 450 KB 门禁)**。
- **`tools/vdprefetch.c`**：宿主 `mincore()+pread()` 与 `--mlock-mb` 兼容告警验证 PASS；ARMv7 交叉编译 **`IDIV_COUNT=0`**。
- **`tools/kmod/zram-lz4/vd_lz4_impl.c`**：宿主 4 KB 页往返压缩解压 PASS（`4096 -> 280 -> 4096 bytes`）；ARMv7 Cortex-A9 freestanding 编译 **`IDIV_COUNT=0`**、**`__aeabi_ldivmod`/`__aeabi_uldivmod` = 0**。
- **`android/MiniStub`**：API 25 桩环境 `javac -source 8 -target 8` **0 错误**（79 个 `.class` 文件，共 **174,543 bytes / 170.5 KB 未压缩字节码**）；`ReadStats.java` 仅保留既有 `android.content.Context` 与 `android.content.SharedPreferences` 导入。

## 四、本地环境验证边界（需在构建机/真机补齐）

1. **AOSP 7.1.1 完整 APK 打包与 DEX 体积**：本地无 Android SDK / `dx` / `aapt`，无法验证最终签名 `MiniStub.apk` 体积严格 `<100 KB`。
2. **`vdminipanel` 最终静态链接**：本地无预编译 `libfbink.a`，本次完成了 `-Wall -Wextra -Werror` mock `fbink.h` 编译及全部 `.o` ARMv7 目标文件与 `IDIV_COUNT=0` 验证。
3. **Kindle 内核模块最终链接与实机加载**：本地无 Amazon 3.0.35 / 3.10.53 / 4.1.15 内核源码树与 Docker 构建环境，`vdloop.ko`、`zram.ko`（lz4 v1.12.0）、`binder.ko` 需在构建机完成最终 `make M=... modules` 链接并在模拟器/真机验证。
4. **仓库外预编译工具**：`vdkaf` / `vdkaf-sf` 及正式发布的 `host/bin/*`、`host/boot/kmod/*` 不在本源码仓库内。
5. **未跟踪构建锁文件**：`tools/vdd/Cargo.lock` 保留用于可复现 Rust 构建。
