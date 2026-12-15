#include "ramdb_atomic.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double atomic_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static uint64_t fnv1a64(const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void fsync_parent_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) return;
    char dir[560];
    size_t n = (size_t)(slash - path);
    if (n >= sizeof(dir)) return;
    memcpy(dir, path, n);
    dir[n] = '\0';
    int dfd = open(dir, O_RDONLY);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
}

static void make_path(char *out, size_t cap, const char *base, const char *suf) {
    snprintf(out, cap, "%s%s", base, suf);
}

static int valid_db_slot(char c) { return c == 'K' || c == 'A' || c == 'B'; }
static int valid_wal_slot(char c) { return c == 'K' || c == 'X' || c == 'A' || c == 'B'; }
static char other_slot(char cur) { return cur == 'A' ? 'B' : 'A'; }

static int write_file_synced(const char *path, const uint8_t *buf, size_t len,
                             ramdb_chunk_cb on_chunk, void *chunk_ctx,
                             const char *fault_stage, ramdb_fault_cb fault, void *fault_ctx) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    const size_t step = 1u << 20; // 1 MiB sequential chunks
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > step) chunk = step;
        if (fault && off > 0 && fault(fault_ctx, fault_stage)) {
            close(fd);
            return -1;
        }
        const double t0 = atomic_now_ms();
        const ssize_t w = pwrite(fd, buf + off, chunk, (off_t)off);
        const double dt = atomic_now_ms() - t0;
        if (w <= 0) {
            close(fd);
            return -1;
        }
        off += (size_t)w;
        if (on_chunk) on_chunk(chunk_ctx, (size_t)w, dt);
    }
    if (fault && fault(fault_ctx, fault_stage)) {
        close(fd);
        return -1;
    }
    if (fsync(fd) != 0 && errno != EINVAL && errno != EROFS) {
        close(fd);
        return -1;
    }
    if (close(fd) != 0) return -1;
    return 0;
}

static int format_manifest(char *out, size_t cap, const ramdb_commit_state *st) {
    char body[160];
    int bn = snprintf(body, sizeof(body), "v1 %c %llu %c %llu",
                      st->db_slot, (unsigned long long)st->db_len,
                      st->wal_slot, (unsigned long long)st->wal_len);
    if (bn <= 0 || (size_t)bn >= sizeof(body)) return -1;
    const uint64_t tag = fnv1a64(body, (size_t)bn);
    int tn = snprintf(out, cap, "%s %016llx\n", body, (unsigned long long)tag);
    if (tn <= 0 || (size_t)tn >= cap) return -1;
    return tn;
}

static int parse_manifest(const char *text, ramdb_commit_state *out) {
    char db_s = 0, wal_s = 0;
    unsigned long long db_l = 0, wal_l = 0, tag = 0;
    if (sscanf(text, "v1 %c %llu %c %llu %llx", &db_s, &db_l, &wal_s, &wal_l, &tag) != 5) return 0;
    if (!valid_db_slot(db_s) || !valid_wal_slot(wal_s)) return 0;
    char body[160];
    int bn = snprintf(body, sizeof(body), "v1 %c %llu %c %llu", db_s, db_l, wal_s, wal_l);
    if (bn <= 0 || (size_t)bn >= sizeof(body)) return 0;
    if (fnv1a64(body, (size_t)bn) != (uint64_t)tag) return 0;
    out->db_slot = db_s;
    out->wal_slot = wal_s;
    out->db_len = (uint64_t)db_l;
    out->wal_len = (uint64_t)wal_l;
    return 1;
}

static void cleanup_staging(const char *db_path, char keep_db, char keep_wal) {
    char p[576];
    if (keep_db != 'A') { make_path(p, sizeof(p), db_path, ".ramA"); unlink(p); }
    if (keep_db != 'B') { make_path(p, sizeof(p), db_path, ".ramB"); unlink(p); }
    if (keep_wal != 'A') { make_path(p, sizeof(p), db_path, "-wal.ramA"); unlink(p); }
    if (keep_wal != 'B') { make_path(p, sizeof(p), db_path, "-wal.ramB"); unlink(p); }
    make_path(p, sizeof(p), db_path, ".ramdb.tmp");
    unlink(p);
}

int ramdb_atomic_recover(const char *db_path, ramdb_fault_cb fault, void *fault_ctx) {
    if (!db_path || !db_path[0]) return 0;
    char mf_path[576], wal_path[576], shm_path[576], src[576];
    make_path(mf_path, sizeof(mf_path), db_path, ".ramdb");
    make_path(wal_path, sizeof(wal_path), db_path, "-wal");
    make_path(shm_path, sizeof(shm_path), db_path, "-shm");

    int fd = open(mf_path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            cleanup_staging(db_path, 0, 0);
            return 0;
        }
        return -1;
    }
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        unlink(mf_path);
        cleanup_staging(db_path, 0, 0);
        return 0;
    }
    buf[n] = '\0';

    ramdb_commit_state st;
    if (!parse_manifest(buf, &st)) {
        unlink(mf_path);
        cleanup_staging(db_path, 0, 0);
        return 0;
    }

    // Step 1: promote DB staging file (if db_slot is A or B)
    if (st.db_slot == 'A' || st.db_slot == 'B') {
        make_path(src, sizeof(src), db_path, st.db_slot == 'A' ? ".ramA" : ".ramB");
        struct stat ss;
        if (stat(src, &ss) == 0) {
            if ((uint64_t)ss.st_size != st.db_len) {
                unlink(mf_path);
                cleanup_staging(db_path, 0, 0);
                return -1;
            }
            if (rename(src, db_path) != 0) return -1;
        } else if (errno != ENOENT) {
            return -1;
        } else {
            // Already promoted by an earlier interrupted recovery; verify live DB size matches.
            if (stat(db_path, &ss) != 0 || (uint64_t)ss.st_size != st.db_len) {
                unlink(mf_path);
                cleanup_staging(db_path, 0, 0);
                return -1;
            }
        }
    }

    if (fault && fault(fault_ctx, "recover_after_db")) return -1;

    // Step 2: promote WAL staging file, remove WAL ('X'), or keep live WAL ('K')
    if (st.wal_slot == 'X') {
        if (unlink(wal_path) != 0 && errno != ENOENT) return -1;
    } else if (st.wal_slot == 'A' || st.wal_slot == 'B') {
        make_path(src, sizeof(src), db_path, st.wal_slot == 'A' ? "-wal.ramA" : "-wal.ramB");
        struct stat ss;
        if (stat(src, &ss) == 0) {
            if ((uint64_t)ss.st_size != st.wal_len) return -1;
            if (rename(src, wal_path) != 0) return -1;
        } else if (errno != ENOENT) {
            return -1;
        }
    }

    if (fault && fault(fault_ctx, "recover_after_wal")) return -1;

    // Step 3: drop stale -shm index so SQLite cleanly rebuilds it from the promoted (db, wal) pair
    unlink(shm_path);
    fsync_parent_dir(db_path);

    // Step 4: remove manifest only AFTER both files are safely in place
    unlink(mf_path);
    cleanup_staging(db_path, 0, 0);
    fsync_parent_dir(db_path);
    return 1;
}

int ramdb_atomic_commit(const char *db_path,
                        ramdb_commit_state *state,
                        int write_db, const uint8_t *db_buf, size_t db_len,
                        int write_wal, const uint8_t *wal_buf, size_t wal_len,
                        ramdb_chunk_cb on_chunk, void *chunk_ctx,
                        ramdb_fault_cb fault, void *fault_ctx) {
    if (!db_path || !db_path[0] || !state) return -1;
    if (!valid_db_slot(state->db_slot)) state->db_slot = 'K';
    if (!valid_wal_slot(state->wal_slot)) state->wal_slot = 'K';

    ramdb_commit_state next = *state;
    char p[576];

    if (write_db) {
        next.db_slot = other_slot(state->db_slot);
        next.db_len = (uint64_t)db_len;
        make_path(p, sizeof(p), db_path, next.db_slot == 'A' ? ".ramA" : ".ramB");
        if (write_file_synced(p, db_buf, db_len, on_chunk, chunk_ctx, "write_db", fault, fault_ctx) != 0)
            return -1;
    }

    if (write_wal) {
        if (wal_len == 0) {
            next.wal_slot = 'X';
            next.wal_len = 0;
        } else {
            next.wal_slot = other_slot(state->wal_slot);
            next.wal_len = (uint64_t)wal_len;
            make_path(p, sizeof(p), db_path, next.wal_slot == 'A' ? "-wal.ramA" : "-wal.ramB");
            if (write_file_synced(p, wal_buf, wal_len, on_chunk, chunk_ctx, "write_wal", fault, fault_ctx) != 0)
                return -1;
        }
    }

    char mf_text[256], mf_tmp[576], mf_live[576];
    int mlen = format_manifest(mf_text, sizeof(mf_text), &next);
    if (mlen <= 0) return -1;
    make_path(mf_tmp, sizeof(mf_tmp), db_path, ".ramdb.tmp");
    make_path(mf_live, sizeof(mf_live), db_path, ".ramdb");

    if (write_file_synced(mf_tmp, (const uint8_t *)mf_text, (size_t)mlen, NULL, NULL,
                          "write_manifest", fault, fault_ctx) != 0)
        return -1;

    if (fault && fault(fault_ctx, "before_rename_manifest")) return -1;

    // Single atomic commit point: flips both DB and WAL generation together.
    if (rename(mf_tmp, mf_live) != 0) return -1;
    fsync_parent_dir(db_path);

    *state = next;
    // Free superseded inactive slot(s) now that the new manifest is durable.
    cleanup_staging(db_path, state->db_slot, state->wal_slot);
    return 0;
}
