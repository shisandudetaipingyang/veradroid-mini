# SPDX-License-Identifier: GPL-3.0-or-later
# Per-model Android properties (stage 2 of the image optimisation; docs/slim-android.md "按机型").
# Sources, later wins per key: models/ram-<256|512|1024>.conf (by MemTotal: < 400 MB, < 700 MB, else), then models/<model>.conf.
props_files() {
    _fn_mt=$(awk '/^MemTotal:/{print $2; exit}' /proc/meminfo 2>/dev/null)
    _fn_c=1024
    [ -n "$_fn_mt" ] && [ "$_fn_mt" -lt 700000 ] 2>/dev/null && _fn_c=512
    [ -n "$_fn_mt" ] && [ "$_fn_mt" -lt 400000 ] 2>/dev/null && _fn_c=256
    [ -f "$VD/models/ram-$_fn_c.conf" ] && printf '%s\n' "$VD/models/ram-$_fn_c.conf"
    _fn_m=$(cat "$SYS/model" 2>/dev/null | tr -d '\r\n')
    case "$_fn_m" in
        ''|*[!a-z0-9_-]*) _fn_m= ;;
    esac
    [ -n "$_fn_m" ] && [ -f "$VD/models/$_fn_m.conf" ] && printf '%s\n' "$VD/models/$_fn_m.conf"
    _fn_sub=${MODEL_SUB:-}
    case "$_fn_sub" in
        ''|*[!a-z0-9_-]*) _fn_sub= ;;
    esac
    [ -n "$_fn_sub" ] && [ "$_fn_sub" != "$_fn_m" ] && [ -f "$VD/models/$_fn_sub.conf" ] && printf '%s\n' "$VD/models/$_fn_sub.conf"
    return 0
}
props_apply() {
    _fn_pf=$R/system/build.prop
    _fn_po=$SYS/props.orig
    [ -f "$_fn_pf" ] || return 0
    _fn_img=$(sed -n 's/^ro\.vd\.image=//p' "$_fn_pf" | head -1)
    if [ -f "$_fn_po" ] && [ "$(sed -n 's/^#image=//p' "$_fn_po")" != "$_fn_img" ]; then
        rm -f "$_fn_po"
    fi
    [ -f "$_fn_po" ] || printf '#image=%s\n' "$_fn_img" > "$_fn_po"

    _fn_want=$(mktemp "${_fn_pf}.want.XXXXXX" 2>/dev/null || printf '%s.want.$$' "$_fn_pf")
    _fn_batch=$(mktemp "${_fn_pf}.batch.XXXXXX" 2>/dev/null || printf '%s.batch.$$' "$_fn_pf")
    _fn_po_new="${_fn_po}.new.$$"

    props_files | while IFS= read -r _fn_f; do
        [ -f "$_fn_f" ] || continue
        sed -n '/^# >>> android props/,/^# <<< android props/s/^#@prop //p' "$_fn_f"
    done | awk '
        {
            sub(/\r$/, "")
            eq = index($0, "=")
            if (eq <= 1) next
            k = substr($0, 1, eq - 1)
            if (k !~ /^[a-z][a-z0-9._-]*$/) next
            if (!(k in seen)) { order[++n] = k; seen[k] = 1 }
            val[k] = substr($0, eq + 1)
        }
        END {
            for (i = 1; i <= n; i++) {
                k = order[i]
                print k "=" val[k]
            }
        }
    ' > "$_fn_want"

    : > "$_fn_batch"
    _fn_cnt=0
    _fn_drops=$(mktemp "${_fn_pf}.drop.XXXXXX" 2>/dev/null || printf '%s.drop.$$' "$_fn_pf")
    : > "$_fn_drops"

    # 1. Restore keys applied earlier that are no longer wanted
    while IFS= read -r _fn_line || [ -n "$_fn_line" ]; do
        case "$_fn_line" in ''|'#'*) continue ;; esac
        _fn_k=${_fn_line%%|*}
        _fn_orig=${_fn_line#*|}
        [ -n "$_fn_k" ] || continue
        if grep -q "^${_fn_k}=" "$_fn_want" 2>/dev/null; then
            continue
        fi
        if [ -n "$_fn_orig" ]; then
            printf '%s\n' "$_fn_orig" >> "$_fn_batch"
        else
            printf '%s\n' "$_fn_k" >> "$_fn_drops"
        fi
        _fn_cnt=$((_fn_cnt + 1))
        t "props: $_fn_k restored${_fn_orig:+ ($_fn_orig)}"
    done < "$_fn_po"

    # Rewrite props.orig keeping only wanted keys
    printf '#image=%s\n' "$_fn_img" > "$_fn_po_new"
    while IFS= read -r _fn_line || [ -n "$_fn_line" ]; do
        case "$_fn_line" in ''|'#'*) continue ;; esac
        _fn_k=${_fn_line%%|*}
        grep -q "^${_fn_k}=" "$_fn_want" 2>/dev/null && printf '%s\n' "$_fn_line" >> "$_fn_po_new"
    done < "$_fn_po"

    # 2. Collect wanted keys (preserve whitespace in values via IFS= read -r)
    while IFS= read -r _fn_kv || [ -n "$_fn_kv" ]; do
        [ -n "$_fn_kv" ] || continue
        _fn_k=${_fn_kv%%=*}
        case "$_fn_k" in
            dalvik.vm.heap*|ro.sf.lcd_density|ro.config.max_starting_bg)
                t "props: $_fn_k is a host setting (memory.sh), ignored"
                continue ;;
        esac
        if ! grep -q "^${_fn_k}|" "$_fn_po_new" 2>/dev/null; then
            _fn_cur=$(awk -v k="$_fn_k" 'index($0, k "=") == 1 { print; exit }' "$_fn_pf" 2>/dev/null)
            printf '%s|%s\n' "$_fn_k" "$_fn_cur" >> "$_fn_po_new"
        fi
        grep -qxF -- "$_fn_kv" "$_fn_pf" 2>/dev/null && continue
        printf '%s\n' "$_fn_kv" >> "$_fn_batch"
        _fn_cnt=$((_fn_cnt + 1))
        t "props: $_fn_kv"
    done < "$_fn_want"

    if [ -s "$_fn_drops" ]; then
        _fn_tmp="${_fn_pf}.dr.$$"
        awk '
            NR == FNR { drop[$0] = 1; next }
            {
                eq = index($0, "=")
                if (eq > 1 && (substr($0, 1, eq - 1) in drop)) next
                print
            }
        ' "$_fn_drops" "$_fn_pf" > "$_fn_tmp" && mv -f "$_fn_tmp" "$_fn_pf" || rm -f "$_fn_tmp"
    fi
    if [ -s "$_fn_batch" ]; then
        if type vd_prop_batch_set >/dev/null 2>&1; then
            vd_prop_batch_set "$_fn_pf" < "$_fn_batch"
        else
            _fn_tmp="${_fn_pf}.bp.$$"
            awk '
                NR == FNR {
                    eq = index($0, "=")
                    if (eq > 1) {
                        k = substr($0, 1, eq - 1)
                        if (!(k in want)) order[++n] = k
                        want[k] = substr($0, eq + 1)
                    }
                    next
                }
                {
                    eq = index($0, "=")
                    if (eq > 1) {
                        k = substr($0, 1, eq - 1)
                        if (k in want) {
                            if (!(k in seen)) { print k "=" want[k]; seen[k] = 1 }
                            next
                        }
                    }
                    print
                }
                END { for (i = 1; i <= n; i++) if (!(order[i] in seen)) print order[i] "=" want[order[i]] }
            ' "$_fn_batch" "$_fn_pf" > "$_fn_tmp" && mv -f "$_fn_tmp" "$_fn_pf" || rm -f "$_fn_tmp"
        fi
    fi
    mv -f "$_fn_po_new" "$_fn_po" 2>/dev/null || rm -f "$_fn_po_new"
    rm -f "$_fn_want" "$_fn_batch" "$_fn_drops"
    [ "$_fn_cnt" -gt 0 ] && chmod 644 "$_fn_pf"
    return 0
}
