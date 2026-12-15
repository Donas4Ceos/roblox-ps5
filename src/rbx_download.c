// First install only. Match the exact split archive tested with this loader.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "mbedtls/sha256.h"
#include "https.h"

#ifndef RBX_DIR
#define RBX_DIR "/data/hydroid/games"
#endif
#define FINAL RBX_DIR "/roblox.xapk"
#define TEMP RBX_DIR "/.roblox-22294.part"
#define EXPECTED 142020600u
static const char digest[] = "b73d289a57be85b3f8863cb56da7cff9fe63c12042886c9a708c697efa60cde7";
static const char url[] = "https://d.apkpure.com/b/XAPK/com.roblox.client?versionCode=22294&arch=arm64-v8a";

void droid_log(const char *, ...);
void droid_show(const char *);
typedef struct {
    FILE *file;
    mbedtls_sha256_context sha;
    size_t bytes;
    unsigned next;
    int accepted, failed;
    time_t start;
} transfer;

static int accept_file(void *ctx, int status, long long length) {
    transfer *t = ctx;
    return t->accepted = status == 200 && (length == EXPECTED || length == -1);
}
static int receive(void *ctx, const void *data, size_t n) {
    transfer *t = ctx;
    if (!t->accepted || n > EXPECTED - t->bytes || time(NULL) - t->start > 600 ||
        fwrite(data, 1, n, t->file) != n || mbedtls_sha256_update(&t->sha, data, n)) {
        t->failed = 1;
        return 0;
    }
    t->bytes += n;
    unsigned percent = (unsigned)(100ull * t->bytes / EXPECTED);
    if (percent >= t->next && percent < 100) {
        char msg[80];
        snprintf(msg, sizeof msg, "Roblox - %u%% (APKPure)", percent);
        droid_show(msg);
        t->next += 25;
    }
    return 1;
}

int rbx_download(void) {
    struct stat st;
    if (stat(FINAL, &st) == 0 || errno != ENOENT) return 0;
    // A power loss can only leave a .part file, which the library ignores.
    unlink(TEMP);
    int fd = open(TEMP, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) return 0;
    transfer t = { .file = fdopen(fd, "wb"), .next = 25, .start = time(NULL) };
    if (!t.file) { close(fd); unlink(TEMP); return 0; }
    droid_show("Roblox 2.748.1527 - APKPure (135 MiB)");
    mbedtls_sha256_init(&t.sha);
    https_req request = {
        .method = "GET", .url = url, .headers = "User-Agent: APKPure/3.20.40\r\nAccept-Encoding: identity\r\n",
        .sink = receive, .head = accept_file, .sink_ctx = &t
    };
    https_resp response = {0};
    unsigned char hash[32];
    char hex[65];
    int ok = !mbedtls_sha256_starts(&t.sha, 0) && https_request(&request, &response) &&
             t.accepted && !t.failed && response.status == 200 && t.bytes == EXPECTED &&
             !mbedtls_sha256_finish(&t.sha, hash);
    mbedtls_sha256_free(&t.sha);
    if (fclose(t.file)) ok = 0;
    if (ok) {
        for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", hash[i]);
        ok = !strcmp(hex, digest);
    }
    int status = response.status;
    https_resp_free(&response);
    if (!ok || stat(FINAL, &st) == 0 || errno != ENOENT || rename(TEMP, FINAL)) {
        unlink(TEMP);
        droid_log("Roblox: download not installed (HTTP %d, %zu bytes, verified %d)", status, t.bytes, ok);
        return 0;
    }
    droid_show("Roblox 2.748.1527 - SHA-256 OK");
    return 1;
}
