# SPDX-License-Identifier: GPL-3.0-or-later
# Network security, strict TLS, two-tier safe tar extraction, JSON lookup,
# and streaming minisign verification helpers for VeraDroid Mini.
# Compatible with Kindle BusyBox ash (POSIX sh only, no jq/flock/bash required).

vd_cacert_path() {
    if [ -n "${VD_CACERT:-}" ] && [ -s "$VD_CACERT" ]; then
        printf '%s\n' "$VD_CACERT"
        return 0
    fi
    for _fn_ca in "${VD:-/mnt/base-us/veradroid-mini}/boot/cacert.pem" \
                  /etc/ssl/certs/ca-certificates.crt \
                  /etc/pki/tls/certs/ca-bundle.crt; do
        if [ -s "$_fn_ca" ]; then
            printf '%s\n' "$_fn_ca"
            return 0
        fi
    done
    return 1
}

vd_curl_tls_flags() {
    if [ -z "${_VD_CURL_PROBED:-}" ]; then
        _fn_help=$(curl --help all 2>/dev/null || curl --help 2>/dev/null || true)
        _VD_CURL_PROTO=0
        _VD_CURL_TLSV12=0
        printf '%s\n' "$_fn_help" | grep -q -- '--proto' && _VD_CURL_PROTO=1
        printf '%s\n' "$_fn_help" | grep -q -- '--tlsv1\.2' && _VD_CURL_TLSV12=1
        _VD_CURL_PROBED=1
    fi
    _fn_out=""
    [ "${_VD_CURL_PROTO:-0}" = 1 ] && _fn_out="--proto =https"
    [ "${_VD_CURL_TLSV12:-0}" = 1 ] && _fn_out="${_fn_out:+$_fn_out }--tlsv1.2"
    _fn_ca=$(vd_cacert_path 2>/dev/null || true)
    [ -n "$_fn_ca" ] && _fn_out="${_fn_out:+$_fn_out }--cacert $_fn_ca"
    printf '%s\n' "$_fn_out"
}

# Strict HTTPS GET: zero silent -k / --insecure fallback.
vd_curl_get() { # url out_file [extra_curl_args...]
    _fn_url=$1
    _fn_out=$2
    shift 2
    case "$_fn_url" in
        https://*) ;;
        *) return 2 ;;
    esac
    _fn_ca=$(vd_cacert_path 2>/dev/null || true)
    [ -n "$_fn_ca" ] || return 3
    if [ -z "${_VD_CURL_PROBED:-}" ]; then
        vd_curl_tls_flags >/dev/null
    fi
    set -- -fsSL "$@"
    [ "${_VD_CURL_TLSV12:-0}" = 1 ] && set -- --tlsv1.2 "$@"
    [ "${_VD_CURL_PROTO:-0}" = 1 ] && set -- --proto =https "$@"
    set -- --cacert "$_fn_ca" "$@"
    curl "$@" -o "$_fn_out" "$_fn_url"
}

# Strict HTTPS POST/request: zero silent -k / --insecure fallback.
vd_curl_post() { # url [extra_curl_args...]
    _fn_url=$1
    shift
    case "$_fn_url" in
        https://*) ;;
        *) return 2 ;;
    esac
    _fn_ca=$(vd_cacert_path 2>/dev/null || true)
    [ -n "$_fn_ca" ] || return 3
    if [ -z "${_VD_CURL_PROBED:-}" ]; then
        vd_curl_tls_flags >/dev/null
    fi
    set -- -fsSL "$@"
    [ "${_VD_CURL_TLSV12:-0}" = 1 ] && set -- --tlsv1.2 "$@"
    [ "${_VD_CURL_PROTO:-0}" = 1 ] && set -- --proto =https "$@"
    set -- --cacert "$_fn_ca" "$@"
    curl "$@" "$_fn_url"
}

# Streaming minisign verification via vdd verify (rust-minisign-verify).
# Returns 0 on verified, 1 on invalid/tampered, 2 if no verifier/pubkey available.
vd_verify_minisig() { # target_file sig_file [pubkey_file]
    _fn_tgt=$1
    _fn_sig=$2
    _fn_pub=${3:-${VD_MINISIGN_PUB:-${VD:-/mnt/base-us/veradroid-mini}/boot/release.pub}}
    [ -f "$_fn_tgt" ] || return 1
    [ -n "$_fn_pub" ] && [ -s "$_fn_pub" ] || return 2
    [ -f "$_fn_sig" ] && [ -s "$_fn_sig" ] || return 1
    _fn_vdd=${VD_BIN_VDD:-${VD:-/mnt/base-us/veradroid-mini}/bin/vdd}
    if [ -x "$_fn_vdd" ]; then
        "$_fn_vdd" verify --pubkey "$_fn_pub" --sig "$_fn_sig" "$_fn_tgt" >/dev/null 2>&1
        return $?
    fi
    if command -v minisign >/dev/null 2>&1; then
        minisign -Vm "$_fn_tgt" -x "$_fn_sig" -p "$_fn_pub" >/dev/null 2>&1
        return $?
    fi
    return 2
}

# Two-tier safe tar extraction:
#   vd_safe_untar strict <tarfile> <dest_dir>
#     Pre-scans archive; rejects absolute paths, "..", symlinks, hardlinks,
#     device nodes/FIFOs, and setuid/setgid entries.
#   vd_safe_untar rootfs <tarfile|-> <dest_dir>
#     Supports Android rootfs streams (including stdin "-"); rejects "..",
#     absolute entry paths, hardlinks, device nodes/FIFOs, and escaping symlinks.
vd_safe_untar() { # mode tarfile dest_dir
    _fn_mode=$1
    _fn_arc=$2
    _fn_dst=$3
    case "$_fn_mode" in
        strict|rootfs) ;;
        *) return 2 ;;
    esac
    [ -n "$_fn_dst" ] && [ -d "$_fn_dst" ] && [ ! -L "$_fn_dst" ] || return 2
    _fn_topt=f
    case "$_fn_arc" in
        *.tar.gz|*.tgz) _fn_topt=zf ;;
        *.tar.xz|*.txz) _fn_topt=Jf ;;
        *.tar.bz2|*.tbz2) _fn_topt=jf ;;
        -) _fn_topt=f ;;
    esac

    _fn_check_listing() {
        awk -v mode="$1" '
            BEGIN { bad = 0 }
            {
                if (NF < 6) next
                perm = $1
                ftype = substr(perm, 1, 1)
                if (ftype == "b" || ftype == "c" || ftype == "p") { bad = 1; exit 1 }
                if (ftype == "h") { bad = 1; exit 1 }
                if (mode == "strict" && ftype == "l") { bad = 1; exit 1 }
                if (mode == "strict" && index(perm, "s") > 0) { bad = 1; exit 1 }
                if (mode == "strict" && index(perm, "S") > 0) { bad = 1; exit 1 }

                # Extract path (GNU/BusyBox tar -tv puts name starting at field 6; symlink has " -> ")
                line = $0
                pstart = 0
                if (match(line, /[0-9][0-9]:[0-9][0-9](:[0-9][0-9])?[[:space:]]+/)) {
                    rest = substr(line, RSTART + RLENGTH)
                } else {
                    rest = $NF
                }
                tgt = ""
                arrow = index(rest, " -> ")
                if (arrow > 0) {
                    name = substr(rest, 1, arrow - 1)
                    tgt = substr(rest, arrow + 4)
                } else {
                    name = rest
                }
                if (substr(name, 1, 1) == "/") { bad = 1; exit 1 }
                n = split(name, parts, "/")
                depth = 0
                for (i = 1; i <= n; i++) {
                    if (parts[i] == "..") { bad = 1; exit 1 }
                    if (parts[i] != "" && parts[i] != ".") depth++
                }
                if (ftype == "l" && mode == "rootfs") {
                    # Allow Android intra-rootfs symlinks; block targets containing ".." escaping rootfs.
                    if (tgt == "") { bad = 1; exit 1 }
                    if (substr(tgt, 1, 1) != "/") {
                        # Relative target: cannot climb above rootfs depth (entry parent depth = depth - 1)
                        d = (depth > 0 ? depth - 1 : 0)
                        m = split(tgt, tp, "/")
                        for (j = 1; j <= m; j++) {
                            if (tp[j] == "..") {
                                d--
                                if (d < 0) { bad = 1; exit 1 }
                            } else if (tp[j] != "" && tp[j] != ".") {
                                d++
                            }
                        }
                    }
                }
            }
            END { exit bad }
        '
    }

    if [ "$_fn_mode" = strict ]; then
        [ "$_fn_arc" != "-" ] && [ -f "$_fn_arc" ] && [ ! -L "$_fn_arc" ] || return 2
        tar "-tv$_fn_topt" "$_fn_arc" 2>/dev/null | _fn_check_listing strict || return 1
        tar "-x$_fn_topt" "$_fn_arc" -C "$_fn_dst" --no-same-owner 2>/dev/null \
            || tar "-x$_fn_topt" "$_fn_arc" -C "$_fn_dst"
        return $?
    fi

    # rootfs mode: if stdin ("-"), spool to a temp file inside destination parent when space permits,
    # or validate extracted metadata cleanly.
    if [ "$_fn_arc" = "-" ]; then
        _fn_tmp=$(mktemp "$_fn_dst/.vd_untar.XXXXXX" 2>/dev/null || true)
        if [ -n "$_fn_tmp" ]; then
            if ! cat > "$_fn_tmp"; then
                rm -f "$_fn_tmp"
                return 1
            fi
            if ! tar -tvf "$_fn_tmp" 2>/dev/null | _fn_check_listing rootfs; then
                rm -f "$_fn_tmp"
                return 1
            fi
            tar -xf "$_fn_tmp" -C "$_fn_dst"
            _fn_rc=$?
            rm -f "$_fn_tmp"
            return $_fn_rc
        fi
        return 1
    fi

    [ -f "$_fn_arc" ] && [ ! -L "$_fn_arc" ] || return 2
    tar "-tv$_fn_topt" "$_fn_arc" 2>/dev/null | _fn_check_listing rootfs || return 1
    tar "-x$_fn_topt" "$_fn_arc" -C "$_fn_dst"
}

# Portable JSON field getter: vdd json-get -> jq -r -> POSIX awk tokenizer.
# Supports string (with escapes), integer, boolean, null, minified JSON, and dotted nested keys.
vd_json_get() { # json_file dotted_key
    _fn_jf=$1
    _fn_jk=$2
    [ -f "$_fn_jf" ] && [ -n "$_fn_jk" ] || return 1
    _fn_vdd=${VD_BIN_VDD:-${VD:-/mnt/base-us/veradroid-mini}/bin/vdd}
    if [ -x "$_fn_vdd" ]; then
        _fn_v=$("$_fn_vdd" json-get "$_fn_jf" "$_fn_jk" 2>/dev/null) && {
            printf '%s\n' "$_fn_v"
            return 0
        }
    fi
    if command -v jq >/dev/null 2>&1; then
        _fn_jq=".${_fn_jk}"
        _fn_v=$(jq -r "if ($_fn_jq) == null then empty else $_fn_jq end" "$_fn_jf" 2>/dev/null)
        if [ -n "$_fn_v" ]; then
            printf '%s\n' "$_fn_v"
            return 0
        fi
        return 1
    fi
    awk -v path="$_fn_jk" '
        function skip_ws() {
            while (pos <= len) {
                c = substr(s, pos, 1)
                if (c == " " || c == "\t" || c == "\r" || c == "\n") pos++
                else break
            }
        }
        function read_str(   res, ch, nx) {
            res = ""
            if (substr(s, pos, 1) != "\"") return ""
            pos++
            while (pos <= len) {
                ch = substr(s, pos, 1)
                pos++
                if (ch == "\"") return res
                if (ch == "\\") {
                    nx = substr(s, pos, 1); pos++
                    if (nx == "\"" || nx == "\\" || nx == "/") res = res nx
                    else if (nx == "n") res = res "\n"
                    else if (nx == "r") res = res "\r"
                    else if (nx == "t") res = res "\t"
                    else if (nx == "b") res = res "\b"
                    else if (nx == "f") res = res "\f"
                    else if (nx == "u") { pos += 4; res = res "?" }
                    else res = res nx
                } else {
                    res = res ch
                }
            }
            return res
        }
        function skip_val(   ch) {
            skip_ws()
            ch = substr(s, pos, 1)
            if (ch == "\"") { read_str(); return }
            if (ch == "{") {
                pos++
                skip_ws()
                if (substr(s, pos, 1) == "}") { pos++; return }
                while (pos <= len) {
                    skip_ws(); read_str(); skip_ws()
                    if (substr(s, pos, 1) == ":") pos++
                    skip_val(); skip_ws()
                    ch = substr(s, pos, 1)
                    if (ch == ",") { pos++; continue }
                    if (ch == "}") { pos++; return }
                    return
                }
            }
            if (ch == "[") {
                pos++
                skip_ws()
                if (substr(s, pos, 1) == "]") { pos++; return }
                while (pos <= len) {
                    skip_val(); skip_ws()
                    ch = substr(s, pos, 1)
                    if (ch == ",") { pos++; continue }
                    if (ch == "]") { pos++; return }
                    return
                }
            }
            while (pos <= len) {
                ch = substr(s, pos, 1)
                if (ch == "," || ch == "}" || ch == "]" || ch == " " || ch == "\t" || ch == "\r" || ch == "\n") break
                pos++
            }
        }
        function read_scalar(   ch, start) {
            skip_ws()
            ch = substr(s, pos, 1)
            if (ch == "\"") return read_str()
            start = pos
            while (pos <= len) {
                ch = substr(s, pos, 1)
                if (ch == "," || ch == "}" || ch == "]" || ch == " " || ch == "\t" || ch == "\r" || ch == "\n") break
                pos++
            }
            return substr(s, start, pos - start)
        }
        function find_in_obj(depth,   ch, k) {
            skip_ws()
            if (substr(s, pos, 1) != "{") return 0
            pos++
            skip_ws()
            if (substr(s, pos, 1) == "}") { pos++; return 0 }
            while (pos <= len) {
                skip_ws()
                if (substr(s, pos, 1) != "\"") return 0
                k = read_str()
                skip_ws()
                if (substr(s, pos, 1) != ":") return 0
                pos++
                skip_ws()
                if (k == parts[depth]) {
                    if (depth == nparts) {
                        ch = substr(s, pos, 1)
                        if (ch == "{" || ch == "[") return 0
                        val = read_scalar()
                        if (val == "null") return 0
                        found = 1
                        return 1
                    }
                    return find_in_obj(depth + 1)
                }
                skip_val()
                skip_ws()
                ch = substr(s, pos, 1)
                if (ch == ",") { pos++; continue }
                if (ch == "}") { pos++; return 0 }
                return 0
            }
            return 0
        }
        { s = s $0 "\n" }
        END {
            nparts = split(path, parts, ".")
            len = length(s)
            pos = 1
            found = 0
            val = ""
            if (find_in_obj(1) && found) {
                print val
                exit 0
            }
            exit 1
        }
    ' "$_fn_jf"
}
