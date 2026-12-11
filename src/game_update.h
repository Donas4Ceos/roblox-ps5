#pragma once
#include <stddef.h>

// The game's newest version, downloaded before it starts - only when /data/hydroid/update.txt
// says where from (no source is built in):
//
//     github Roblox-DeployHistory-Updates/android-runner
//     cert <sha256 of a signing certificate to trust, 64 hex digits>   (any number of lines)
//
// The repository's latest release: its tag the versionCode, its assets the base APK and its
// config.* splits (the layout of that repository, a copy of Google Play's files). Each APK
// downloaded is checked before it is used: its v2/v3 signature (apk_verify.c) by a trusted
// certificate (the cert lines, else the ones built in for that package), the package, the
// version, base or split as named. Anything wrong (no network, a bad file): the game stays as it
// was. The version it replaces goes to <games>/old/ (the one before that is deleted).
//
// The console's update.txt (config) is read first; without it, the app's own (APP0/update.txt:
// a release of the app can bring its source; update_default_config). A line "off" turns it off.
//
// show: progress for the screen. 1 when a new version was put in, 0 nothing to do, -1 failed.
int game_update_check(const char *pkg, const char *games_dir, const char *config, void (*show)(const char *text));

// For the Quick menu: 1 on (repo: its source), 0 turned off (repo: the source it would use), -1
// no source anywhere
int update_state(const char *config, char *repo, size_t repo_n);
// On or off, and the source when repo isn't NULL / "" (owner/repo): written to the console's
// update.txt (the certificates it named kept). 0, or -1 (not owner/repo, can't write)
int update_set(const char *config, int on, const char *repo);
extern const char *update_default_config; // APP0 "/update.txt"

// ---- the pieces, for tests ----------------------------------------------------------------

#define UPDATE_FILES 8
typedef struct {
    long long version;              // the release's tag (a versionCode)
    int n;                          // files[0]: the base; then its splits
    char url[UPDATE_FILES][512];
    char name[UPDATE_FILES][128];
} update_release;

// A GitHub release's JSON: its tag and the assets this console needs (the base, the arm64 /
// density / English config splits; not other CPUs' or languages'). 0, or -1 (no tag, no base).
int update_parse_release(const char *json, update_release *r);

// update.txt's text: its source ("owner/repo"), its trusted certificates (as 32-byte SHA-256s).
// How many certificates; -1 when it names no source; -2 when a line says "off".
int update_parse_config(const char *text, char *repo, size_t repo_n, unsigned char certs[][32], int max);

// A config split this console wants: arm64_v8a, a screen density, English
int update_split_wanted(const char *file_name);
