#pragma once
#include <stddef.h>
#include <stdint.h>

// Ping-pong 2-phase atomic snapshot persistence for a SQLite (db, wal) pair.
// Live `db_path` and `wal_path` are never rewritten or unlinked in place while
// the app runs. Snapshots are written to inactive ping-pong staging files
// (`<db>.ramA`/`.ramB`, `<db>-wal.ramA`/`.ramB`), fsynced, and committed by a
// single atomic rename of `<db>.ramdb.tmp` -> `<db>.ramdb`.
//
// Slot codes stored in the manifest:
//   'K' = keep live file on disk untouched
//   'X' = remove live file on disk (empty / unlinked WAL)
//   'A' = promote .ramA staging file
//   'B' = promote .ramB staging file
typedef struct {
    char db_slot;
    char wal_slot;
    uint64_t db_len;
    uint64_t wal_len;
} ramdb_commit_state;

typedef void (*ramdb_chunk_cb)(void *ctx, size_t chunk_bytes, double chunk_ms);
typedef int (*ramdb_fault_cb)(void *ctx, const char *stage);

// Recover/promote any committed snapshot for `db_path` before SQLite opens it.
// Idempotent: safe even if power is lost mid-recovery.
// Returns 1 if promoted, 0 if no committed snapshot existed (cleaned stale staging files), -1 on error.
int ramdb_atomic_recover(const char *db_path, ramdb_fault_cb fault, void *fault_ctx);

// Atomically commit a consistent (db, wal) snapshot.
// - If `write_db == 0`, `state->db_slot` is preserved (no rewrite of main .db).
// - If `write_db != 0`, writes `db_buf[0..db_len)` to the inactive db slot ('A'/'B').
// - If `write_wal == 0`, `state->wal_slot` is preserved.
// - If `write_wal != 0` and `wal_len == 0`, sets `wal_slot = 'X'` (remove WAL on promote).
// - If `write_wal != 0` and `wal_len > 0`, writes `wal_buf[0..wal_len)` to the inactive wal slot ('A'/'B').
// Returns 0 on success (updating `*state`), -1 on error (leaving previous committed state intact).
int ramdb_atomic_commit(const char *db_path,
                        ramdb_commit_state *state,
                        int write_db, const uint8_t *db_buf, size_t db_len,
                        int write_wal, const uint8_t *wal_buf, size_t wal_len,
                        ramdb_chunk_cb on_chunk, void *chunk_ctx,
                        ramdb_fault_cb fault, void *fault_ctx);
