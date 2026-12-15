#pragma once
#include <stddef.h>

// The game's newest version, downloaded before it starts - game_update_check: only when
// /data/hydroid/update.txt says where from (no source is built in; Roblox for PS5 doesn't call it,
// see game_update_when_needed below):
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
// The same with update.txt's text given (config: only named in the log)
int game_update_from(const char *pkg, const char *games_dir, const char *text, const char *config, void (*show)(const char *text));

// ---- Roblox for PS5: a new version only when the one here stopped working ---------------------
// The app keeps the version it was tested with. Only when the game itself says it is too old for
// Roblox's servers (android_shim.c: "Disconnected due to unsupported version...", a WrongVersion /
// ProtocolMismatch disconnect) is a request written (marker: "auto <its version>"), or from the
// Quick menu ("manual"). At the next start game_update_when_needed then:
//   - "auto": asks Roblox's server too (clientsettings' mobile-client-version, as Roblox's own app
//     does); "None" there: no update, the request dropped;
//   - downloads the newest release from update.txt's source, else update_default_source (base +
//     arm64 split, ~155 MB; x86_64 only with update_want_x86), each APK checked as above;
//   - drops the request once the new version is in (or there is no newer one).
// Without a request: nothing, no network. update.txt's "off" turns this off too.
int game_update_when_needed(const char *pkg, const char *games_dir, const char *config, const char *marker,
                            void (*show)(const char *text));
#define UPDATE_MARKER "/data/hydroid/update-needed.txt" // (outside the app's folder: a store's update leaves it)
int update_request(const char *marker, const char *why); // 0, or -1 (can't write)
int update_requested(const char *marker);                // 1 when a request waits
extern const char *update_default_source;                 // "Roblox-DeployHistory-Updates/android-runner"
extern int update_want_x86;                               // the config.x86_64 split too (X86Native): 0
extern volatile long long update_got, update_total;       // the file downloading now: bytes in, of (-1 not known)
extern volatile int update_file_at, update_file_n;        // which file of how many (0: none downloading)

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

// A config split this console wants: arm64_v8a (x86_64 with update_want_x86), a screen density, English
int update_split_wanted(const char *file_name);
