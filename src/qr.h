// qr.h — a QR code for a short text (a page's address) to show on screen
#pragma once
#include <stdint.h>

#define QR_MAX_SIZE 41 // version 6: 41 x 41 modules

// text (up to 106 bytes) as a QR code: byte mode, error correction M, the smallest version (1 to
// 6) it fits. modules[y * size + x] = 1 for a dark module. 1, or 0 when the text is too long.
int qr_encode(const char *text, uint8_t modules[QR_MAX_SIZE * QR_MAX_SIZE], int *size);
