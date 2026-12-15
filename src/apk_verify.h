#pragma once
#include <stddef.h>
#include <stdint.h>

// An APK's v2 / v3 signature checked as Android checks it at install (the signer's signature over
// its signed data, the contents' digest in it, its certificate holding its key): 0 and the signing
// certificate's SHA-256 in cert_sha256; -1 with why (a changed or unsigned APK).
int apk_verify(const char *apk, uint8_t cert_sha256[32], char *why, size_t why_n);

// that SHA-256 as 64 lower-case hex digits
void apk_cert_hex(const uint8_t sha256[32], char out[65]);
