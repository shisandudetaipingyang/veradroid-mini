/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VD_COVER_SQLITE_H
#define VD_COVER_SQLITE_H

#include <stdbool.h>
#include <stddef.h>

typedef bool (*vd_cover_try_url_fn)(const char *url, size_t ulen, void *ctx,
                                    char *out_path, size_t out_sz);

bool vd_is_plausible_bookid(const char *s, size_t n);
bool vd_url_has_bookid(const char *url, const char *book_id, bool numeric_id);
bool vd_is_cover_url(const char *url);

/*
 * Open a private copy of a WeRead SQLite DB (plus optional -wal) using SQLite 3.55.0
 * with SQLITE_OPEN_READWRITE + PRAGMA locking_mode=EXCLUSIVE + PRAGMA query_only=ON.
 * Reads Setting table (Reading_book_id / Last_Read_Book).
 * Cleans up temp directory unconditionally.
 */
bool vd_cover_sqlite_read_bookid(const char *db_path, char *out_id, size_t out_sz);

/*
 * Query the Book table in a private copy of WRReader (+ optional -wal) for cover URLs
 * matching book_id, scoring URL hits (3 = URL contains book_id token, 2 = cover URL on row),
 * and calling try_url() to resolve into a cached local file.
 * Returns best score (0, 2, or 3).
 */
int vd_cover_sqlite_find_cover(const char *db_path, const char *book_id,
                               vd_cover_try_url_fn try_url, void *ctx,
                               char *out_path, size_t out_sz);

#endif /* VD_COVER_SQLITE_H */
