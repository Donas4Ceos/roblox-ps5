#ifndef APK_H
#define APK_H

#include <stddef.h>
#include <stdint.h>

// The game's APK (a zip): its libraries and assets are read from it directly.
int apk_open(const char *path);   // 0 = ok
int apk_is_open(void);

// Each archive opened (a split APK = base + config.* APKs), in order.
int apk_archive_count(void);
const char *apk_archive_path(int i);

// Copies the entry (e.g. "lib/arm64-v8a/libgodot_android.so") to dest, unless
// a file of the same size is already there. 0 = ok.
int apk_extract(const char *name, const char *dest);
// The same, a chunk at a time (an 800 MB OBB must not go through memory). 0 = ok.
int apk_extract_stream(const char *name, const char *dest);
// Extract one entry from a specific APK/zip path without adding it to the open archive list.
// When force is 0, skips extraction if dest already has the exact uncompressed size. 0 = ok.
int apk_extract_from(const char *apk_path, const char *entry_name, const char *dest, int force);
// An entry in memory (malloc'd, free it), its size in *size; NULL: not there.
void *apk_load(const char *name, size_t *size);

// Calls fn for each entry whose name starts with prefix.
void apk_each(const char *prefix, void (*fn)(const char *name, void *ctx), void *ctx);

// Java's AssetManager.openFd(name): an fd, its data's start and length (a compressed asset unpacked
// into cache_dir first). -1: no such asset.
int apk_asset_fd(const char *asset_name, const char *cache_dir, int64_t *start, int64_t *len);

// AAssetManager_* / AAsset_* / AAssetDir_* over assets/ in the APK.
void *apk_resolve(const char *name);

#endif
