#include "ramdb_atomic.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_all(const char *path, const uint8_t *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    assert(fd >= 0);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        assert(w > 0);
        off += (size_t)w;
    }
    assert(close(fd) == 0);
}

static void assert_file_eq(const char *path, const uint8_t *exp, size_t exp_len) {
    struct stat st;
    assert(stat(path, &st) == 0);
    assert((size_t)st.st_size == exp_len);
    uint8_t *got = malloc(exp_len ? exp_len : 1);
    assert(got != NULL);
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    size_t off = 0;
    while (off < exp_len) {
        ssize_t r = read(fd, got + off, exp_len - off);
        assert(r > 0);
        off += (size_t)r;
    }
    close(fd);
    if (exp_len > 0) assert(memcmp(got, exp, exp_len) == 0);
    free(got);
}

static void assert_missing(const char *path) {
    struct stat st;
    assert(stat(path, &st) != 0 && errno == ENOENT);
}

typedef struct {
    const char *trigger;
    int fired;
} fault_ctx;

static int fault_at(void *ctx, const char *stage) {
    fault_ctx *fc = ctx;
    if (fc->trigger && !strcmp(fc->trigger, stage)) {
        fc->fired++;
        return 1;
    }
    return 0;
}

static void fill_pattern(uint8_t *buf, size_t n, uint8_t seed) {
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)(seed + (i * 31u) + (i >> 8));
}

int main(void) {
    char dir[] = "/tmp/test_ramdb_atomic_XXXXXX";
    assert(mkdtemp(dir) != NULL);

    char db[512], wal[512], shm[512], mf[512];
    snprintf(db, sizeof(db), "%s/rbx-storage.db", dir);
    snprintf(wal, sizeof(wal), "%s/rbx-storage.db-wal", dir);
    snprintf(shm, sizeof(shm), "%s/rbx-storage.db-shm", dir);
    snprintf(mf, sizeof(mf), "%s/rbx-storage.db.ramdb", dir);

    // Prepare multi-chunk (>1 MiB) buffers to exercise mid-write fault injection too
    const size_t sz0 = 64 * 1024;
    const size_t sz1 = (1u << 20) + 12345;
    const size_t sz2 = (1u << 20) + 54321;
    uint8_t *db0 = malloc(sz0), *wal0 = malloc(sz0);
    uint8_t *db1 = malloc(sz1), *wal1 = malloc(sz1);
    uint8_t *db2 = malloc(sz2), *wal2 = malloc(sz2);
    assert(db0 && wal0 && db1 && wal1 && db2 && wal2);
    fill_pattern(db0, sz0, 0x11);
    fill_pattern(wal0, sz0, 0x22);
    fill_pattern(db1, sz1, 0x33);
    fill_pattern(wal1, sz1, 0x44);
    fill_pattern(db2, sz2, 0x55);
    fill_pattern(wal2, sz2, 0x66);

    // 1. Seed initial consistent live pair (db0, wal0) + stale shm
    write_all(db, db0, sz0);
    write_all(wal, wal0, sz0);
    write_all(shm, (const uint8_t *)"stale-shm", 9);

    // Clean boot recovery with no manifest does nothing and keeps live files intact
    assert(ramdb_atomic_recover(db, NULL, NULL) == 0);
    assert_file_eq(db, db0, sz0);
    assert_file_eq(wal, wal0, sz0);

    // 2. Crash injection at every stage BEFORE manifest rename MUST leave (db0, wal0) untouched
    const char *pre_commit_stages[] = { "write_db", "write_wal", "write_manifest", "before_rename_manifest" };
    for (size_t i = 0; i < sizeof(pre_commit_stages) / sizeof(pre_commit_stages[0]); i++) {
        ramdb_commit_state st = { 'K', 'K', 0, 0 };
        fault_ctx fc = { pre_commit_stages[i], 0 };
        assert(ramdb_atomic_commit(db, &st, 1, db1, sz1, 1, wal1, sz1, NULL, NULL, fault_at, &fc) == -1);
        assert(fc.fired >= 1);
        assert(ramdb_atomic_recover(db, NULL, NULL) == 0);
        assert_file_eq(db, db0, sz0);
        assert_file_eq(wal, wal0, sz0);
    }

    // 3. WAL-only commit (db untouched -> 'K', wal -> 'A') + verify live inode untouched until recover
    ramdb_commit_state st = { 'K', 'K', 0, 0 };
    struct stat before_ino, during_ino;
    assert(stat(db, &before_ino) == 0);
    assert(ramdb_atomic_commit(db, &st, 0, NULL, 0, 1, wal1, sz1, NULL, NULL, NULL, NULL) == 0);
    assert(st.db_slot == 'K' && st.wal_slot == 'A');
    assert(stat(db, &during_ino) == 0 && during_ino.st_ino == before_ino.st_ino); // live DB inode never replaced!
    // Crash mid-second commit (write_wal into B) -> recovery MUST still promote committed (db0, wal1)!
    {
        fault_ctx fc = { "write_wal", 0 };
        assert(ramdb_atomic_commit(db, &st, 0, NULL, 0, 1, wal2, sz2, NULL, NULL, fault_at, &fc) == -1);
        assert(fc.fired >= 1);
    }
    assert(ramdb_atomic_recover(db, NULL, NULL) == 1);
    assert_file_eq(db, db0, sz0);
    assert_file_eq(wal, wal1, sz1);
    assert_missing(shm);
    assert_missing(mf);

    // 4. Full checkpoint commit: DB -> A (db1), WAL truncated to 0 -> 'X'
    st = (ramdb_commit_state){ 'K', 'K', 0, 0 };
    write_all(shm, (const uint8_t *)"stale-shm-2", 11);
    assert(ramdb_atomic_commit(db, &st, 1, db1, sz1, 1, NULL, 0, NULL, NULL, NULL, NULL) == 0);
    assert(st.db_slot == 'A' && st.wal_slot == 'X');
    // Second commit in same session: ping-pong DB A->B (db2) + WAL X->A (wal2)
    assert(ramdb_atomic_commit(db, &st, 1, db2, sz2, 1, wal2, sz2, NULL, NULL, NULL, NULL) == 0);
    assert(st.db_slot == 'B' && st.wal_slot == 'A');

    // 5. Double-crash DURING recovery: crash after DB promote, then after WAL promote, then finish cleanly!
    {
        fault_ctx fc1 = { "recover_after_db", 0 };
        assert(ramdb_atomic_recover(db, fault_at, &fc1) == -1);
        assert(fc1.fired == 1);
        // Manifest must still exist so next boot resumes!
        struct stat mst;
        assert(stat(mf, &mst) == 0);

        fault_ctx fc2 = { "recover_after_wal", 0 };
        assert(ramdb_atomic_recover(db, fault_at, &fc2) == -1);
        assert(fc2.fired == 1);
        assert(stat(mf, &mst) == 0);

        // Final boot finishes recovery idempotently -> exact (db2, wal2) with -shm and manifest cleaned!
        assert(ramdb_atomic_recover(db, NULL, NULL) == 1);
        assert_file_eq(db, db2, sz2);
        assert_file_eq(wal, wal2, sz2);
        assert_missing(shm);
        assert_missing(mf);
    }

    // 6. Checkpoint commit removing WAL ('X') promotes cleanly and unlinks live WAL
    st = (ramdb_commit_state){ 'K', 'K', 0, 0 };
    assert(ramdb_atomic_commit(db, &st, 1, db1, sz1, 1, NULL, 0, NULL, NULL, NULL, NULL) == 0);
    assert(ramdb_atomic_recover(db, NULL, NULL) == 1);
    assert_file_eq(db, db1, sz1);
    assert_missing(wal);

    // 7. Corrupted manifest is ignored safely without harming live DB
    write_all(mf, (const uint8_t *)"v1 A 999999 B 12345 bad0000000000000\n", 37);
    assert(ramdb_atomic_recover(db, NULL, NULL) == 0);
    assert_file_eq(db, db1, sz1);
    assert_missing(mf);

    // Cleanup temp dir
    unlink(db);
    unlink(wal);
    unlink(shm);
    unlink(mf);
    rmdir(dir);
    free(db0); free(wal0); free(db1); free(wal1); free(db2); free(wal2);
    printf("test_ramdb_atomic: all checks passed\n");
    return 0;
}
