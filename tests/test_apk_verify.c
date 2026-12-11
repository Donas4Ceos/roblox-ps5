// Host tests for src/apk_verify.c, on APKs signed by tests/sign_fixtures.py.
//   test_apk_verify <folder> <rsa cert sha256> <ec cert sha256>
#include <stdio.h>
#include <string.h>
#include "apk_verify.h"

static int failures;

static void expect(const char *dir, const char *name, int ok, const char *cert, const char *why_has) {
    char path[512], why[160], hex[65] = "";
    uint8_t sha[32];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    const int rc = apk_verify(path, sha, why, sizeof why);
    if (rc == 0) apk_cert_hex(sha, hex);
    const int pass = ok ? rc == 0 && !strcmp(hex, cert) : rc != 0 && strstr(why, why_has) != NULL;
    printf("%s %s: rc %d%s%s\n", pass ? "ok  " : "FAIL", name, rc, rc ? ", " : "", rc ? why : "");
    if (!pass) failures++;
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *d = argv[1], *rsa = argv[2], *ec = argv[3];
    expect(d, "v2-rsa.apk", 1, rsa, NULL);
    expect(d, "v2-rsa-sha512.apk", 1, rsa, NULL);
    expect(d, "v2-pss.apk", 1, rsa, NULL);
    expect(d, "v3-rsa.apk", 1, rsa, NULL);
    expect(d, "v31-rsa.apk", 1, rsa, NULL);
    expect(d, "v2-ecdsa.apk", 1, ec, NULL);
    expect(d, "changed.apk", 0, NULL, "changed after signing");
    expect(d, "other-cert.apk", 0, NULL, "isn't the signer's");
    expect(d, "unsigned.apk", 0, NULL, "no v2/v3 signature");
    expect(d, "missing.apk", 0, NULL, "can't open");
    if (failures) fprintf(stderr, "%d check(s) failed\n", failures);
    else printf("test_apk_verify: all checks passed\n");
    return failures != 0;
}

// (https.c's, on the console: mbedTLS's entropy source; verifying needs no randomness)
int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    FILE *f = fopen("/dev/urandom", "rb");
    *olen = f ? fread(output, 1, len, f) : 0;
    if (f) fclose(f);
    return 0;
}
