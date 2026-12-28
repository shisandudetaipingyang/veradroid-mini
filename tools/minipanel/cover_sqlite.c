/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "cover_sqlite.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "sqlite3.h"

#define VD_COVER_TMP_PREFIX "vdcover-"
#define VD_COVER_MAX_BYTES  (24ULL * 1024ULL * 1024ULL)
#define VD_COVER_STALE_SEC  60

static bool is_bookid_char(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_' || c == '-';
}

bool vd_is_plausible_bookid(const char *s, size_t n) {
    if (!s || n < 5 || n > 40) return false;
    bool has_digit = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!is_bookid_char(c)) return false;
        if (c >= '0' && c <= '9') has_digit = true;
    }
    return has_digit;
}

bool vd_is_cover_url(const char *url) {
    if (!url) return false;
    return strstr(url, "cover") != NULL || strstr(url, "wrepub") != NULL;
}

bool vd_url_has_bookid(const char *url, const char *book_id, bool numeric_id) {
    if (!url || !book_id || !book_id[0]) return false;
    size_t blen = strlen(book_id);
    for (const char *p = strstr(url, book_id); p; p = strstr(p + 1, book_id)) {
        unsigned char b = (p > url) ? (unsigned char)p[-1] : '/';
        unsigned char a = (unsigned char)p[blen];
        if (numeric_id) {
            if ((b >= '0' && b <= '9') || (a >= '0' && a <= '9')) continue;
        } else {
            if (is_bookid_char(b) && b != '_' && b != '-') continue;
            if (is_bookid_char(a) && a != '_' && a != '-') continue;
        }
        return true;
    }
    return false;
}

static bool is_numeric_str(const char *s) {
    if (!s || !s[0]) return false;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
    }
    return true;
}

static uint64_t copy_budget_bytes(void) {
    struct statvfs sv;
    uint64_t cap = VD_COVER_MAX_BYTES;
    if (statvfs("/tmp", &sv) == 0 && sv.f_frsize > 0) {
        uint64_t avail = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
        uint64_t third = avail / 3ULL;
        if (third < cap) cap = third;
    }
    return cap;
}

static void remove_temp_dir(const char *dir) {
    if (!dir || !dir[0]) return;
    static const char *const files[] = {
        "WRReader", "WRReader-wal", "WRReader-shm", "WRReader-journal"
    };
    char p[512];
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        int n = snprintf(p, sizeof(p), "%s/%s", dir, files[i]);
        if (n > 0 && (size_t)n < sizeof(p)) {
            unlink(p);
        }
    }
    rmdir(dir);
}

static void sweep_stale_tmp_dirs(void) {
    DIR *d = opendir("/tmp");
    if (!d) return;
    time_t now = time(NULL);
    uid_t me = geteuid();
    struct dirent *de;
    size_t plen = strlen(VD_COVER_TMP_PREFIX);
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, VD_COVER_TMP_PREFIX, plen) != 0) continue;
        char full[512];
        int n = snprintf(full, sizeof(full), "/tmp/%s", de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (st.st_uid != me) continue;
        if (now > st.st_mtime && (now - st.st_mtime) < VD_COVER_STALE_SEC) continue;
        remove_temp_dir(full);
    }
    closedir(d);
}

static bool copy_file_nofollow(const char *src, const char *dst, uint64_t max_bytes, uint64_t *copied_out) {
    int sfd = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (sfd < 0) return false;

    struct stat st;
    if (fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > max_bytes) {
        close(sfd);
        return false;
    }

    int dfd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dfd < 0) {
        close(sfd);
        return false;
    }

    uint8_t buf[32768];
    uint64_t total = 0;
    bool ok = true;

    for (;;) {
        ssize_t r = read(sfd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (r == 0) break;
        total += (uint64_t)r;
        if (total > max_bytes) {
            ok = false;
            break;
        }
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(dfd, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (!ok) break;
    }

    if (close(dfd) != 0) ok = false;
    close(sfd);
    if (!ok) {
        unlink(dst);
        return false;
    }
    if (copied_out) *copied_out = total;
    return true;
}

static sqlite3 *open_private_copy(const char *db_path, char tmpdir[64]) {
    sweep_stale_tmp_dirs();
    uint64_t budget = copy_budget_bytes();
    if (budget < 4096) return NULL;

    struct stat dst;
    if (lstat(db_path, &dst) != 0 || !S_ISREG(dst.st_mode) || dst.st_size < 100 ||
        (uint64_t)dst.st_size > budget) {
        return NULL;
    }

    snprintf(tmpdir, 64, "/tmp/%sXXXXXX", VD_COVER_TMP_PREFIX);
    if (!mkdtemp(tmpdir)) return NULL;

    char copy_db[128];
    char copy_wal[128];
    char src_wal[540];
    snprintf(copy_db, sizeof(copy_db), "%s/WRReader", tmpdir);
    snprintf(copy_wal, sizeof(copy_wal), "%s/WRReader-wal", tmpdir);

    uint64_t copied = 0;
    if (!copy_file_nofollow(db_path, copy_db, budget, &copied)) {
        remove_temp_dir(tmpdir);
        tmpdir[0] = '\0';
        return NULL;
    }

    int wl = snprintf(src_wal, sizeof(src_wal), "%s-wal", db_path);
    if (wl > 0 && (size_t)wl < sizeof(src_wal)) {
        struct stat wst;
        if (lstat(src_wal, &wst) == 0 && S_ISREG(wst.st_mode) && wst.st_size > 0) {
            if (copied + (uint64_t)wst.st_size > budget ||
                !copy_file_nofollow(src_wal, copy_wal, budget - copied, NULL)) {
                /* If WAL exceeds budget or cannot be copied safely, abort so we don't serve stale data */
                remove_temp_dir(tmpdir);
                tmpdir[0] = '\0';
                return NULL;
            }
        }
    }

    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(copy_db, &db, SQLITE_OPEN_READWRITE, NULL);
    if (rc != SQLITE_OK || !db) {
        if (db) sqlite3_close(db);
        remove_temp_dir(tmpdir);
        tmpdir[0] = '\0';
        return NULL;
    }

    /* Exclusive locking lets SQLite recover copied WAL cleanly without external -shm races;
     * query_only guarantees our queries never mutate the copy. */
    sqlite3_exec(db, "PRAGMA busy_timeout=500;", NULL, NULL, NULL);
    if (sqlite3_exec(db, "PRAGMA locking_mode=EXCLUSIVE;", NULL, NULL, NULL) != SQLITE_OK ||
        sqlite3_exec(db, "PRAGMA query_only=ON;", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        remove_temp_dir(tmpdir);
        tmpdir[0] = '\0';
        return NULL;
    }
    return db;
}

static bool col_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool safe_ident(const char *s) {
    if (!s || !s[0]) return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool detect_setting_cols(sqlite3 *db, char key_col[64], char val_col[64]) {
    key_col[0] = '\0';
    val_col[0] = '\0';
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(Setting);", -1, &stmt, NULL) != SQLITE_OK) {
        return false;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *name = sqlite3_column_text(stmt, 1);
        if (!name) continue;
        const char *ns = (const char *)name;
        if (!safe_ident(ns)) continue;
        if (col_eq_ci(ns, "key") || col_eq_ci(ns, "name") || col_eq_ci(ns, "k")) {
            snprintf(key_col, 64, "%s", ns);
        } else if (col_eq_ci(ns, "val") || col_eq_ci(ns, "value") || col_eq_ci(ns, "v")) {
            snprintf(val_col, 64, "%s", ns);
        }
    }
    sqlite3_finalize(stmt);
    return key_col[0] != '\0' && val_col[0] != '\0';
}

static bool query_setting_key(sqlite3 *db, const char *key_col, const char *val_col,
                              const char *key, char *out_id, size_t out_sz, bool *found_empty) {
    *found_empty = false;
    char sql[256];
    int sl = snprintf(sql, sizeof(sql),
                      "SELECT \"%s\" FROM Setting WHERE \"%s\" = ?1 ORDER BY rowid DESC LIMIT 1;",
                      val_col, key_col);
    if (sl <= 0 || (size_t)sl >= sizeof(sql)) return false;

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);

    bool ok = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *txt = sqlite3_column_text(stmt, 0);
        int len = sqlite3_column_bytes(stmt, 0);
        if (!txt || len <= 0) {
            *found_empty = true;
        } else if (vd_is_plausible_bookid((const char *)txt, (size_t)len) && (size_t)len < out_sz) {
            memcpy(out_id, txt, (size_t)len);
            out_id[len] = '\0';
            ok = true;
        }
    }
    sqlite3_finalize(stmt);
    return ok;
}

static bool read_bookid_once(const char *db_path, char *out_id, size_t out_sz, bool *db_err) {
    *db_err = false;
    char tmpdir[64];
    tmpdir[0] = '\0';
    sqlite3 *db = open_private_copy(db_path, tmpdir);
    if (!db) {
        *db_err = true;
        return false;
    }

    char key_col[64], val_col[64];
    bool ok = false;
    if (detect_setting_cols(db, key_col, val_col)) {
        bool cleared = false;
        if (query_setting_key(db, key_col, val_col, "Reading_book_id", out_id, out_sz, &cleared)) {
            ok = true;
        } else {
            bool empty_last = false;
            if (query_setting_key(db, key_col, val_col, "Last_Read_Book", out_id, out_sz, &empty_last)) {
                ok = true;
            }
            (void)empty_last;
        }
        (void)cleared;
    }

    sqlite3_close(db);
    remove_temp_dir(tmpdir);
    return ok;
}

bool vd_cover_sqlite_read_bookid(const char *db_path, char *out_id, size_t out_sz) {
    if (!db_path || !out_id || out_sz < 2) return false;
    out_id[0] = '\0';
    for (int attempt = 0; attempt < 2; attempt++) {
        bool db_err = false;
        if (read_bookid_once(db_path, out_id, out_sz, &db_err)) return true;
        if (!db_err) return false;
        if (attempt == 0) {
            struct timespec ts = { 0, 50000000L }; /* 50 ms retry once */
            nanosleep(&ts, NULL);
        }
    }
    return false;
}

static bool detect_book_cols(sqlite3 *db, char id_col[64], char cover_col[64]) {
    id_col[0] = '\0';
    cover_col[0] = '\0';
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(Book);", -1, &stmt, NULL) != SQLITE_OK) {
        return false;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *name = sqlite3_column_text(stmt, 1);
        if (!name) continue;
        const char *ns = (const char *)name;
        if (!safe_ident(ns)) continue;
        if (col_eq_ci(ns, "bookid") || col_eq_ci(ns, "book_id") ||
            (id_col[0] == '\0' && col_eq_ci(ns, "id"))) {
            snprintf(id_col, 64, "%s", ns);
        } else if (col_eq_ci(ns, "cover") || col_eq_ci(ns, "coverurl") || col_eq_ci(ns, "cover_url")) {
            snprintf(cover_col, 64, "%s", ns);
        }
    }
    sqlite3_finalize(stmt);
    return id_col[0] != '\0' && cover_col[0] != '\0';
}

static int find_cover_once(const char *db_path, const char *book_id,
                           vd_cover_try_url_fn try_url, void *ctx,
                           char *out_path, size_t out_sz, bool *db_err) {
    *db_err = false;
    char tmpdir[64];
    tmpdir[0] = '\0';
    sqlite3 *db = open_private_copy(db_path, tmpdir);
    if (!db) {
        *db_err = true;
        return 0;
    }

    int best = 0;
    bool numeric_id = is_numeric_str(book_id);
    char id_col[64], cover_col[64];
    if (detect_book_cols(db, id_col, cover_col)) {
        char sql[256];
        int sl = snprintf(sql, sizeof(sql),
                          "SELECT \"%s\" FROM Book WHERE \"%s\" = ?1 LIMIT 8;",
                          cover_col, id_col);
        if (sl > 0 && (size_t)sl < sizeof(sql)) {
            sqlite3_stmt *stmt = NULL;
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, book_id, -1, SQLITE_STATIC);
                while (best < 3 && sqlite3_step(stmt) == SQLITE_ROW) {
                    const unsigned char *txt = sqlite3_column_text(stmt, 0);
                    int ulen = sqlite3_column_bytes(stmt, 0);
                    if (!txt || ulen < 16) continue;
                    const char *url = (const char *)txt;
                    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) continue;
                    if (!vd_is_cover_url(url)) continue;
                    int sc = vd_url_has_bookid(url, book_id, numeric_id) ? 3 : 2;
                    if (sc <= best) continue;
                    char hit[512];
                    if (try_url(url, (size_t)ulen, ctx, hit, sizeof(hit))) {
                        best = sc;
                        snprintf(out_path, out_sz, "%s", hit);
                    }
                }
                sqlite3_finalize(stmt);
            }
        }
    }

    sqlite3_close(db);
    remove_temp_dir(tmpdir);
    return best;
}

int vd_cover_sqlite_find_cover(const char *db_path, const char *book_id,
                               vd_cover_try_url_fn try_url, void *ctx,
                               char *out_path, size_t out_sz) {
    if (!db_path || !book_id || !book_id[0] || !try_url || !out_path || out_sz < 2) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool db_err = false;
        int sc = find_cover_once(db_path, book_id, try_url, ctx, out_path, out_sz, &db_err);
        if (sc > 0 || !db_err) return sc;
        if (attempt == 0) {
            struct timespec ts = { 0, 50000000L }; /* 50 ms retry once */
            nanosleep(&ts, NULL);
        }
    }
    return 0;
}
