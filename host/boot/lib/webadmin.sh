# SPDX-License-Identifier: GPL-3.0-or-later
# 管理网页（VeraHome 的“传输”网页，Transfer.java / WebAdmin.java）要宿主做的事。由 cmd.sh 的 `wa <编号>` 进来。
#
# 为什么不直接做成普通的 FIFO 命令：$X/ctl/cmd 是 666，Android 里任何应用都能写。这里有的请求能产生 root 级效果
# （加 SSH 公钥、开 SSH、关自动更新），有的会把内容交出去（截屏、日志）。所以：
#   - VeraHome 先把请求写进它自己的私有目录 /data/data/com.veradroid.home/files/hostreq/<编号>.req（别的应用进不去），
#     FIFO 里只传 32 位十六进制的随机编号；
#   - 宿主只认：普通文件、不是符号链接、属主正好是 VeraHome 的 uid（packages.list 里查）。读完就删；
#   - 请求第一行是“动词 参数”，第二行是可选的数据（只有 SSH 公钥用）。动词走白名单，参数逐个校验，绝不 eval；
#   - 结果写到 $X/wa/<编号>.out：目录属 root（0711，别的应用建不了文件、也列不出文件名），结果文件属 VeraHome、0400。
# 管理网页本身要 PIN 登录；这一层防的是“装在 Android 里的别的应用”冒充网页。
WA_PKG=com.veradroid.mini
WA_OUT=$X/wa

# wa_do 里的记录写到 stderr（进 VeraDroid 的日志），不能混进写给网页的结果里
wa_log() { t "$@" >&2; }
wa_uid() { awk -v p=$WA_PKG '$1 == p { print $2; exit }' $SYS/data/system/packages.list 2>/dev/null; }

wa_request() { # 编号
    n=$1
    case "$n" in ''|*[!0-9a-f]*) t "wa: bad id"; return 1 ;; esac
    [ ${#n} -eq 32 ] || { t "wa: bad id"; return 1; }
    u=$(wa_uid)
    case "$u" in ''|*[!0-9]*) t "wa: VeraHome uid unknown"; return 1 ;; esac
    f=
    _why=missing
    for _cand in "$SYS/data/user/0/$WA_PKG/files/hostreq/$n.req" "$SYS/data/data/$WA_PKG/files/hostreq/$n.req"; do
        if [ -L "$_cand" ]; then
            _why="symlink ($_cand)"
            continue
        fi
        if [ ! -f "$_cand" ]; then
            continue
        fi
        _fu=$(stat -c %u "$_cand" 2>/dev/null)
        if [ "$_fu" != "$u" ]; then
            _why="uid mismatch (got ${_fu:-?}, want $u)"
            continue
        fi
        f=$_cand
        break
    done
    if [ -z "$f" ]; then
        t "wa: request $n rejected ($_why)"
        mkdir -p $WA_OUT 2>/dev/null && chown 0:0 $WA_OUT 2>/dev/null && chmod 711 $WA_OUT 2>/dev/null && printf 'error=rejected:%s\n' "$_why" | wa_put "$n" "$u"
        return 1
    fi
    req=$(head -c 9000 "$f" 2>/dev/null)
    rm -f "$f"
    l1=$(printf '%s\n' "$req" | sed -n 1p | tr -cd 'A-Za-z0-9 ._-' | cut -c1-200)
    l2=$(printf '%s\n' "$req" | sed -n 2p | tr -d '\r')
    verb=${l1%% *}; arg=
    [ "$verb" = "$l1" ] || arg=${l1#* }
    mkdir -p $WA_OUT && chown 0:0 $WA_OUT && chmod 711 $WA_OUT || { t "wa: cannot prepare $WA_OUT for $n ($verb)"; return 1; }
    # 只留最近的 12 个已完成结果（只清理 *.out，不碰正在写的 .tmp；截屏一张两兆，放在内存盘里）
    ls -t "$WA_OUT"/*.out 2>/dev/null | tail -n +13 | while read -r o; do
        b=${o##*/}
        case "${b%.out}" in ''|*[!0-9a-f]*) ;; *) [ "${b%.out}.out" = "$b" ] && rm -f "$WA_OUT/$b" ;; esac
    done
    # 轻量且需同步当前 shell 内存态的动词留在当前进程执行，其余所有耗时 IO/哈希/安装/备份/诊断动词一律后台异步执行，绝不阻塞 cmd_listen
    case "$verb" in
        updatebackup|updatechannel|ctlack)
            wa_do "$n" "$u" "$verb" "$arg" "$l2" ;;
        *)
            _wlog=${LOG:-/dev/null}
            ( : >>"$_wlog" ) 2>/dev/null || _wlog=/dev/null
            ( exec 3>&- 3<&-; wa_do "$n" "$u" "$verb" "$arg" "$l2" ) </dev/null >>"$_wlog" 2>&1 & ;;
    esac
}

# The leading newline ends any half line an app left in the FIFO (audit r108 #3B): without it "junk" + "<token> install ..." became one line
# and the token was no longer first. The junk line that results is an unknown verb and ignored.
wa_trusted() { [ -n "${CMD_TOK:-}" ] && printf '\n%s %s\n' "$CMD_TOK" "$*" > $X/ctl/cmd; }
# "fifo": VeraHome's way to send the verbs the FIFO now refuses from other apps (cmd.sh gate): the whole line is the data line of the request.
wa_fifo() { # 一整行命令
    [ -n "$1" ] || return 1
    case "${1%% *}" in reclaim|appset|compile|dns|storage|quit_full|directboot|mini-update|diag|mini-clean-cache|rescan_apks|nativepanel|savertrans|wereadcover|fwd|bt) wa_trusted "$1" ;; *) t "wa fifo: '${1%% *}' is not a gated verb"; return 1 ;; esac
}

# 标准输入 -> $WA_OUT/<编号>.out（先写临时文件，改好属主和权限再改名，VeraHome 看到 .out 就是完整的）
wa_put() { # 编号 uid
    o=$WA_OUT/$1
    head -c 4194304 > "$o.tmp" && chown "$2" "$o.tmp" && chmod 400 "$o.tmp" && mv -f "$o.tmp" "$o.out" || rm -f "$o.tmp"
}

# 审计 r108 #15：耗时动词都在后台并行跑，同一类请求（SSH 公钥读-改-写、adb 开关与看门狗的到时关闭）要一个接一个做：
# 类别各一把目录锁（$W/wa.lock.<类别>，里面记持有者 pid；持有者没了就接管），最多等 60 秒。
wa_lock_mtime() { stat -c %Y "$1" 2>/dev/null || stat -f %m "$1" 2>/dev/null; }
wa_with() { # 类别 命令...
    _wl=$W/wa.lock.$1; shift; _wi=0
    until mkdir "$_wl" 2>/dev/null; do
        _wo=$(cat "$_wl/pid" 2>/dev/null)
        case "$_wo" in
            ''|*[!0-9]*)
                _wt=$(wa_lock_mtime "$_wl")
                case "$_wt" in ''|*[!0-9]*) ;; *)
                    [ $(( $(date +%s) - _wt )) -ge 10 ] && { rm -rf "$_wl"; continue; }
                ;; esac ;;
            *)
                if ! kill -0 "$_wo" 2>/dev/null; then rm -rf "$_wl"; continue; fi ;;
        esac
        _wi=$((_wi + 1)); [ $_wi -le 600 ] || { wa_log "wa: lock $_wl busy for 60 s, giving up"; return 1; }
        usleep 100000 2>/dev/null || sleep 1
    done
    _wp=$$; read -r _wp _ < /proc/self/stat 2>/dev/null || true
    echo "$_wp" > "$_wl/pid" 2>/dev/null
    "$@"; _wr=$?
    rm -rf "$_wl"
    return $_wr
}

wa_do() { # 编号 uid 动词 参数 数据
    n=$1; u=$2; verb=$3; arg=$4; data=$5
    case "$verb" in
    adbstate) wa_adbstate | wa_put "$n" "$u" ;;
    adbstart) { wa_with adb wa_adbstart "$arg"; wa_adbstate; } | wa_put "$n" "$u" ;;
    adbstop)  { wa_with adb wa_adbstop web; wa_adbstate; } | wa_put "$n" "$u" ;;
    adbkeyadd) { wa_with adb wa_adbkeyadd "$data"; wa_adbstate; } | wa_put "$n" "$u" ;;
    adbkeydel) { wa_with adb wa_adbkeydel "$arg"; wa_adbstate; } | wa_put "$n" "$u" ;;
    autoupdate) wa_autoupdate "$arg" | wa_put "$n" "$u" ;;
    updatechannel) wa_updatechannel "$arg" | wa_put "$n" "$u" ;;
    # 更新前备份 / 已备份的数据（backup.sh）：改设置、列出、删除。删除只认 backup.sh 自己拼出来的路径
    updatebackup)
        if type vb_setmode >/dev/null 2>&1; then
            vb_setmode "$arg" | wa_put "$n" "$u"
            settings_load >/dev/null 2>&1 || true
            settings_publish >/dev/null 2>&1 || true
        else
            echo "error=unknown" | wa_put "$n" "$u"
        fi ;;
    backups)  { if type vb_info >/dev/null 2>&1; then echo "ok=1"; vb_info; else echo "error=unknown"; fi; } | wa_put "$n" "$u" ;;
    backupdel) { if type vb_del >/dev/null 2>&1; then echo "ok=1"; wa_with backup vb_del "$arg"; vb_info; else echo "error=unknown"; fi; } | wa_put "$n" "$u" ;;
    storage)  { echo "ok=1"; st_info; } | wa_put "$n" "$u" ;;
    storageresize) case "$arg" in ''|*[!0-9]*) echo "error=nan" ;; *) st_request "$arg"; st_cmd info >/dev/null 2>&1 ;; esac | wa_put "$n" "$u" ;;
    storageauto) case "$arg" in 0|1) st_cmd auto "$arg" >/dev/null 2>&1; echo "ok=1"; st_info ;; *) echo "error=bad value" ;; esac | wa_put "$n" "$u" ;;
    wifipsk)  { type wifi_psk_put >/dev/null 2>&1 && wifi_psk_put "$arg" "$data" || echo "error=unknown"; } | wa_put "$n" "$u" ;;   # 新 Wi-Fi 的密码（cmd.sh wifi_connect）
    # Root-level commands only VeraHome may start (the FIFO verbs are refused unless they carry CMD_TOK, cmd.sh)
    diag-upload|feedback|quit_full|directboot|mini-update|diag|mini-clean-cache|rescan_apks|nativepanel|savertrans|wereadcover|fwd|bt)
        if [ -n "$arg" ]; then wa_trusted "$verb" "$arg"; else wa_trusted "$verb"; fi ;;
    # 面板“卸载 VeraDroid Mini”（MiniUninstall.java）：参数空 = 保留微信读书的书和账号，purge = 全部删除（uninstall.sh VD_PURGE=1）
    uninstall) case "$arg" in '') wa_trusted uninstall ;; purge) wa_trusted uninstall purge ;; *) wa_log "wa: bad uninstall mode '$arg'" ;; esac ;;
    fifo)     wa_fifo "$data" ;;
    # 书和媒体放在 Kindle 空间（media.sh）：开关会在下次启动时搬用户的文件，只认 VeraHome 来的请求（FIFO 谁都能写），info 也走这里
    media)    wa_trusted media "$arg" ;;
    uninstallapp) case "$arg" in ''|*[!A-Za-z0-9._]*) ;; *) wa_trusted uninstallapp "$arg" ;; esac ;;
    saverdel) { type saver_delete >/dev/null 2>&1 && saver_delete "$arg" || echo "error=unknown"; } | wa_put "$n" "$u" ;;   # 屏保页删 veradroid/screensaver 里的图（saver.sh saver_delete）
    ctlack)   type ctl_ack >/dev/null 2>&1 && ctl_ack "$arg" wa ;;   # 桌面看完的 ctl 文件（cmd.sh ctl_ack）；不写结果
    *) wa_log "wa: unknown request '$verb'"; echo "error=unknown" | wa_put "$n" "$u" ;;
    esac
}

wa_autoupdate() { # 0|1|notify|?   （0 关闭，1 自动安装，notify 只提醒：发现新版本只写 $VD/update.available，不装）
    case "$1" in
    0) echo 0 > $VD/autoupdate; wa_log "web: auto update off" ;;
    1|notify)
       echo "$1" > $VD/autoupdate; wa_log "web: auto update $1"
       # 关着开机时更新程序根本没起来：现在起一个（和 veradroid.sh 一样从 tmpfs 副本运行）
       ap=$(cat $W/autoupdate.pid 2>/dev/null)
       if ! { [ -n "$ap" ] && kill -0 "$ap" 2>/dev/null; } && [ -f "$VD/boot/lib/auto-update.sh" ]; then
           cp "$VD/boot/lib/auto-update.sh" $W/auto-update.sh 2>/dev/null && ( cd / && exec setsid sh $W/auto-update.sh ) </dev/null >/dev/null 2>&1 &
       fi ;;
    '?') ;;
    *) echo "error=bad value"; return ;;
    esac
    echo "ok=1"
    case "$(cat $VD/autoupdate 2>/dev/null)" in 0) echo "autoupdate=0" ;; notify) echo "autoupdate=notify" ;; *) echo "autoupdate=1" ;; esac
}

wa_updatechannel() { # stable|beta
    case "$1" in
    stable|beta)
        vd_conf_set "$SYS/settings.conf" UPDATE_CHANNEL "$1" || { echo "error=save"; return 1; }
        printf '%s\n' "$1" > "$VD/channel.tmp" 2>/dev/null && mv -f "$VD/channel.tmp" "$VD/channel" 2>/dev/null || rm -f "$VD/channel.tmp"
        rm -f "$VD/update.available"
        settings_load >/dev/null 2>&1
        settings_publish >/dev/null 2>&1
        wa_log "web: update channel $1"
        echo "ok=1"
        echo "channel=$1" ;;
    *) echo "error=bad value" ;;
    esac
}

# ---------------------------------------------------------------- 无线调试（adb over Wi-Fi，docs/adb-wifi.md）
# 默认关。只认用户自己电脑的 adb 公钥（~/.android/adbkey.pub），没有“在 Kindle 上点允许”这一步（没有那个界面），
# 公钥不对的电脑永远是 unauthorized。打开时把公钥装进 Android 的 /data/misc/adb/adb_keys，关掉时删掉；
# 到时间（默认 30 分钟，最多 4 小时）由看门狗自动关（wa_adb_tick）。端口 5555 只在开着时放行。
# 没有 IPv6 的内核（老机型 3.0 / 4.1）上 Android 7.1 的 adbd 只会建 AF_INET6 监听 socket，开不了：直接说不支持。
WA_ADBB=/mnt/us/veradroid-mini/adb                       # 用户的公钥（也可以插 USB 把 adbkey.pub 拷成 adb/adb_keys）
WA_ADBPORT=5555
wa_adb_validkeys() {   # “行号<TAB>原行”：一行一把，base64 正好 700 个字符（524 字节的 RSA 公钥），后面可带含空格的注释
    [ -f "$WA_ADBB/adb_keys" ] && [ ! -L "$WA_ADBB/adb_keys" ] || return 0
    tr -d '\r' < "$WA_ADBB/adb_keys" | sed '1s/^\xef\xbb\xbf//' | awk '
        $1 ~ /^QAAAA[A-Za-z0-9+\/]+=*$/ && length($1) == 700 { print NR "\t" $0 }'
}
wa_adb_ipv6() { [ -e /proc/net/if_inet6 ] || [ -e /proc/net/tcp6 ]; }
wa_adb_on() { [ "$(adb_sh_t 8 'getprop init.svc.adbd; getprop service.adb.tcp.port' 2>/dev/null | tr -d '\r' | tr '\n' ' ')" = "running $WA_ADBPORT " ]; }
wa_adb_fwd_off() {
    if [ -f $W/adbfwd.ipt ]; then iptables -D INPUT -i "$(cut -d: -f2 $W/adbfwd.ipt)" -p tcp --dport "$(cut -d: -f1 $W/adbfwd.ipt)" -j ACCEPT 2>/dev/null; rm -f $W/adbfwd.ipt; fi
    if [ -f $W/adbfwd.id ]; then
        [ -S $W/slirp.sock ] && $VD/bin/slirpctl $W/slirp.sock "{\"execute\":\"remove_hostfwd\",\"arguments\":{\"id\":$(cat $W/adbfwd.id)}}" >/dev/null 2>&1
        rm -f $W/adbfwd.id
    fi
}
wa_adb_fwd_on() {   # 和传书的 fwd_on 一样，但用自己的记录文件（两个可以同时开）
    wa_adb_fwd_off
    if [ "$(cat $W/mode 2>/dev/null)" != chroot ] && ! hostns; then
        [ -x $VD/bin/slirpctl ] && [ -S $W/slirp.sock ] || { echo "adb.error=noslirp"; return 1; }
        r=$($VD/bin/slirpctl $W/slirp.sock "{\"execute\":\"add_hostfwd\",\"arguments\":{\"proto\":\"tcp\",\"host_addr\":\"0.0.0.0\",\"host_port\":$WA_ADBPORT,\"guest_addr\":\"$NET.15\",\"guest_port\":$WA_ADBPORT}}" 2>&1)
        id=$(echo "$r" | sed -n 's/.*"id":\([0-9]*\).*/\1/p')
        [ -n "$id" ] || { echo "adb.error=fwd"; wa_log "adb: forward failed: $r"; return 1; }
        echo $id > $W/adbfwd.id
    fi
    fdev=$(type wifi_dev >/dev/null 2>&1 && wifi_dev); [ -n "$fdev" ] || fdev=wlan0
    iptables -C INPUT -i $fdev -p tcp --dport $WA_ADBPORT -j ACCEPT 2>/dev/null || iptables -I INPUT -i $fdev -p tcp --dport $WA_ADBPORT -j ACCEPT 2>/dev/null
    iptables -C INPUT -i $fdev -p tcp --dport $WA_ADBPORT -j ACCEPT 2>/dev/null && echo "$WA_ADBPORT:$fdev" > $W/adbfwd.ipt
    return 0
}
wa_adbstate() {
    wa_adb_on && echo "adb.running=1" || echo "adb.running=0"
    echo "adb.port=$WA_ADBPORT"
    wa_adb_ipv6 && echo "adb.supported=1" || echo "adb.supported=0"
    ip=$(ifconfig wlan0 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p' | head -1)
    [ -n "$ip" ] || ip=$(ifconfig eth0 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p' | head -1)
    echo "adb.ip=$ip"
    u=$(cat $W/adb.until 2>/dev/null); now=$(cut -d. -f1 /proc/uptime)
    case "$u" in ''|*[!0-9]*) ;; *) [ "$u" -gt "$now" ] && echo "adb.left=$(( (u - now + 59) / 60 ))" ;; esac
    wa_adb_validkeys | awk '{ c = ""; for (i = 3; i <= NF; i++) c = c (c == "" ? "" : " ") $i
        gsub(/[^A-Za-z0-9@._+:= -]/, "", c); printf "adb.key=%d|%s|%s\n", ++k, substr($2, 689, 12), substr(c, 1, 60) }'
}
wa_adbstart() { # 分钟（5..240，默认 30）
    m=$1; case "$m" in ''|*[!0-9]*) m=30 ;; esac; [ "$m" -ge 5 ] || m=5; [ "$m" -le 240 ] || m=240
    wa_adb_ipv6 || { echo "adb.error=noipv6"; return 1; }
    [ -n "$(wa_adb_validkeys)" ] || { echo "adb.error=nokey"; return 1; }
    [ -f $W/booted ] || { echo "adb.error=notbooted"; return 1; }
    d=$SYS/data/misc/adb
    mkdir -p $d && chown 1000:2000 $d && chmod 2750 $d || { echo "adb.error=dir"; return 1; }
    [ -L $d/adb_keys ] && rm -f $d/adb_keys
    wa_adb_validkeys | cut -f2 > $d/adb_keys.tmp && chown 1000:2000 $d/adb_keys.tmp && chmod 640 $d/adb_keys.tmp && mv -f $d/adb_keys.tmp $d/adb_keys \
        || { rm -f $d/adb_keys.tmp; echo "adb.error=write"; return 1; }
    echo $(( $(cut -d. -f1 /proc/uptime) + m * 60 )) > $W/adb.until
    # 只有 adb_keys 里的电脑能连，靠的是 ro.adb.secure=1。legacy 镜像里有；PW6 / k49 的镜像里没设（测试机 实测：空的时候
    # 任何电脑 adb connect 都直接是 device，不认公钥）。ro.* 没设过时 root 可以设一次（之后谁也改不回去），adbd 启动时读它。
    # 设不上、或者读回来不是 1，就绝不打开。
    sec=$(adb_sh_t 8 'getprop ro.adb.secure' 2>/dev/null | tr -d '\r\n')
    [ "$sec" = 1 ] || { adb_sh_t 8 'setprop ro.adb.secure 1' >/dev/null 2>&1; sec=$(adb_sh_t 8 'getprop ro.adb.secure' 2>/dev/null | tr -d '\r\n'); }
    [ "$sec" = 1 ] || { echo "adb.error=insecure"; wa_log "adb: ro.adb.secure is '$sec', not starting"; wa_adbstop fail >/dev/null; return 1; }
    wa_adb_fwd_on || { wa_adbstop fail >/dev/null; return 1; }
    # 重启 adbd 让它读新的端口、公钥和 ro.adb.secure
    adb_sh_t 10 "setprop ctl.stop adbd; setprop service.adb.tcp.port $WA_ADBPORT; setprop ctl.start adbd" >/dev/null 2>&1
    i=0; while [ $i -lt 10 ] && ! wa_adb_on; do sleep 1; i=$((i+1)); done
    wa_adb_on || { echo "adb.error=start"; wa_adbstop fail >/dev/null; return 1; }
    echo "$(cat $W/adb.until) $m" > $X/ctl/adb.on 2>/dev/null   # 桌面的设置开关读它（只是显示，不当凭据）
    echo "adb.msg=started"; wa_log "adb: on for $m min (port $WA_ADBPORT, $(wa_adb_validkeys | wc -l) key(s))"
}
wa_adbstop() { # 原因（web / timeout / stop）
    why=${1:-web}
    if [ "$why" = timeout ]; then
        # 自动超时路径：容器冻结或停 adbd 失败时保留 adb.until 与转发规则，待解冻后下个 tick 重试
        if [ -f $W/saver_frozen ] || [ -f $W/frozen ] || [ -f $W/idlefz ]; then
            return 1
        fi
        if ! adb_sh_t 10 "setprop ctl.stop adbd && setprop service.adb.tcp.port ''" >/dev/null 2>&1; then
            wa_log "adb: auto-off deferred (stop adbd failed)"
            return 1
        fi
    else
        adb_sh_t 10 "setprop ctl.stop adbd; setprop service.adb.tcp.port ''" >/dev/null 2>&1
    fi
    rm -f $SYS/data/misc/adb/adb_keys $W/adb.until $X/ctl/adb.on
    wa_adb_fwd_off
    echo "adb.msg=stopped"; wa_log "adb: off ($why)"
}
wa_adb_tick() {   # 看门狗每轮：到时间就关（冻结态跳过，解冻后自动重试）
    [ -f $W/adb.until ] || return 0
    [ -f $W/saver_frozen ] || [ -f $W/frozen ] || [ -f $W/idlefz ] || {
        u=$(cat $W/adb.until 2>/dev/null)
        if [ -d $W/wa.lock.adb ]; then
            _wp=$(cat $W/wa.lock.adb/pid 2>/dev/null)
            if [ -n "$_wp" ] && kill -0 "$_wp" 2>/dev/null; then return 0; fi
            _wt=$(wa_lock_mtime $W/wa.lock.adb)
            case "$_wt" in ''|*[!0-9]*) ;; *)
                [ -z "$_wp" ] && [ $(( $(date +%s) - _wt )) -lt 10 ] && return 0
            ;; esac
            rm -rf $W/wa.lock.adb
        fi
        case "$u" in ''|*[!0-9]*) wa_with adb wa_adbstop bad >/dev/null 2>&1; return 0 ;; esac
        [ "$(cut -d. -f1 "${WA_UPTIME:-/proc/uptime}")" -ge "$u" ] && wa_with adb wa_adbstop timeout >/dev/null 2>&1
    }
    return 0
}
wa_adbkeyadd() { # adbkey.pub 那一行
    k=$(printf '%s' "$1" | tr -d '\r' | sed 's/^\xef\xbb\xbf//; s/[ \t]*$//')
    printf '%s\n' "$k" | grep -qE '^QAAAA[A-Za-z0-9+/]+=*( [A-Za-z0-9@._+:=-]+)?$' || { echo "adb.error=badkey"; wa_log "adb: rejected a key line"; return 1; }
    blob=${k%% *}
    [ ${#blob} -eq 700 ] || { echo "adb.error=badkey"; return 1; }
    mkdir -p "$WA_ADBB" || { echo "adb.error=dir"; return 1; }
    kf=$WA_ADBB/adb_keys
    [ -L "$kf" ] && { echo "adb.error=symlink"; return 1; }
    if wa_adb_validkeys | awk -v b="$blob" '$2 == b { f = 1; exit } END { exit !f }'; then echo "adb.msg=exists"; return 0; fi
    [ "$(wa_adb_validkeys | wc -l)" -lt 10 ] || { echo "adb.error=toomany"; return 1; }
    printf '%s\n' "$k" >> "$kf" || { echo "adb.error=write"; return 1; }
    sync
    echo "adb.msg=added"; wa_log "adb: key added"
}
wa_adbkeydel() { # 第几把（adb.key= 的编号）
    case "$1" in ''|*[!0-9]*) echo "adb.error=bad index"; return 1 ;; esac
    kf=$WA_ADBB/adb_keys
    [ -f "$kf" ] && [ ! -L "$kf" ] || { echo "adb.error=nofile"; return 1; }
    ln=$(wa_adb_validkeys | sed -n "${1}p" | cut -f1)
    [ -n "$ln" ] || { echo "adb.error=nokey"; return 1; }
    tr -d '\r' < "$kf" | sed '1s/^\xef\xbb\xbf//' | awk -v n="$ln" 'NR != n' > "$kf.tmp" && mv -f "$kf.tmp" "$kf" || { rm -f "$kf.tmp"; echo "adb.error=write"; return 1; }
    sync
    # 开着时马上生效：删光最后一把公钥直接停掉 ADB；还有剩余公钥则原子写回并重启 adbd 吊销内存态公钥
    if [ -z "$(wa_adb_validkeys)" ]; then
        wa_adbstop keydel >/dev/null
    elif [ -f $SYS/data/misc/adb/adb_keys ] || wa_adb_on; then
        d=$SYS/data/misc/adb
        [ -L $d/adb_keys ] && rm -f $d/adb_keys
        if wa_adb_validkeys | cut -f2 > $d/adb_keys.tmp && chown 1000:2000 $d/adb_keys.tmp && chmod 640 $d/adb_keys.tmp && mv -f $d/adb_keys.tmp $d/adb_keys; then
            adb_sh_t 10 "setprop ctl.stop adbd; setprop service.adb.tcp.port $WA_ADBPORT; setprop ctl.start adbd" >/dev/null 2>&1
        else
            rm -f $d/adb_keys.tmp; wa_adbstop fail >/dev/null
        fi
    fi
    echo "adb.msg=deleted"; wa_log "adb: key $1 deleted"
}
