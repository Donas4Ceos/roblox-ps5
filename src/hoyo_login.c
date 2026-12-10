// hoyo_login.c — a HoYoverse account sign-in for miHoYo's games (any of them: the ids, keys and
// URLs are the game's own, from its assets/server_env_config.json), in place of the
// Combo SDK's login window. On Android that window is the SDK's own Java views and web page; none
// of it exists here, so the game's login_login heard "no account" and its title screen waited for
// ever (2026-11-27). The same two requests the SDK makes, with the game's own ids (its
// assets/server_env_config.json and channel_config: app_id 4, channel 1, its app key; the
// password's RSA key from its Java, com.miHoYo.support.utils.RSAUtils):
//   1. the account: hk4e-sdk-os /hk4e_global/mdk/shield/api/login (e-mail, password RSA'd)
//      -> uid and a game token
//   2. the game's session: /hk4e_global/combo/granter/login/v2/login (uid + token, signed)
//      -> open_id and combo_token, what the game's own servers take.
// The e-mail and password are typed on the console's keyboard and sent to HoYoverse only. Only
// the uid and game token are kept (hoyo_account.txt in the game's folder), for the next start:
// no password is stored. HoYoverse's captcha (its risk check) is Geetest's web puzzle, in the
// console's browser (hoyo_captcha, below).

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"

#include "android_shim.h"
#include "apk.h"
#include "game_settings.h"
#include "https.h"
#include "web_check.h"

// (the game's own: classes3.dex, the key its SDK encrypts the password with)
static const char hoyo_rsa_key[] = "-----BEGIN PUBLIC KEY-----\n"
                                   "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDDvekdPMHN3AYhm/vktJT+YJr7cI5DcsNKqdsx5DZX0gDuWFuIjzdwButrIYPNmRJ1G8ybDIF7oDW2eEpm5sMbL9zs\n"
                                   "9ExXCdvqrn51qELbqj0XxtMTIpaCHFSI50PfPpTFV9Xt/hmyVwokoOXFlAEgCn+Q\n"
                                   "CgGs52bFoYMtyi+xEQIDAQAB\n"
                                   "-----END PUBLIC KEY-----\n";

// ---- small helpers ---------------------------------------------------------------------------

// the text of a JSON string member "key" (the first one after from), unescaped; 1 when found
static int json_str(const char *json, const char *key, char *out, size_t room) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = json ? strstr(json, pat) : NULL;
    if (!p || !room) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    size_t n = 0;
    if (*p != '"') { // a number, true / false
        while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && n + 1 < room) out[n++] = *p++;
        out[n] = 0;
        return n > 0;
    }
    p++;
    while (*p && *p != '"' && n + 1 < room) {
        if (*p == '\\' && p[1]) {
            p++;
            char c = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == '/' ? '/' : *p;
            if (*p == 'u') { p += 4; c = '?'; } // (\u escapes: not in what we read)
            out[n++] = c;
            p++;
            continue;
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return 1;
}
static int json_int(const char *json, const char *key, int fallback) {
    char v[32];
    return json_str(json, key, v, sizeof(v)) ? atoi(v) : fallback;
}
static void json_esc(const char *in, char *out, size_t room) {
    size_t k = 0;
    for (; *in && k + 7 < room; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') out[k++] = '\\', out[k++] = (char)c;
        else if (c < 0x20) k += (size_t)snprintf(out + k, room - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
}

static mbedtls_ctr_drbg_context drbg;
static mbedtls_entropy_context entropy;
static int drbg_ready(void) {
    static int ready;
    if (!ready) {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        ready = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)"hoyo", 4) == 0;
    }
    return ready;
}

// this console's device id for HoYoverse (made once, kept in the game's folder)
static const char *hoyo_device(void) {
    static char id[40];
    if (id[0]) return id;
    char p[512];
    FILE *f = fopen(game_path(p, sizeof(p), "hoyo_device.txt"), "r");
    if (f) {
        if (fgets(id, sizeof(id), f)) id[strcspn(id, "\r\n")] = 0;
        fclose(f);
    }
    if (strlen(id) < 16) {
        unsigned char r[16] = { 0 };
        if (drbg_ready()) mbedtls_ctr_drbg_random(&drbg, r, sizeof(r));
        snprintf(id, sizeof(id), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4],
                 r[5], (r[6] & 0x0f) | 0x40, r[7], (r[8] & 0x3f) | 0x80, r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
        f = fopen(p, "w");
        if (f) { fprintf(f, "%s\n", id); fclose(f); }
    }
    return id;
}
// the same id for the game's own asks (the Combo SDK's info_get_device_id: SDKInfo.deviceId(),
// the one its sign-in answer carries as device_id)
const char *hoyo_device_id(void) { return hoyo_device(); }

// ---- the game's own SDK settings -------------------------------------------------------------
// Every miHoYo game's APK carries its Combo SDK's settings, assets/server_env_config.json (Genshin
// Impact: hk4e_global; Honkai: Star Rail: hkrpg_global; Zenless Zone Zero: nap_global; Honkai
// Impact 3rd: bh3_global): its ids, keys and the URLs its SDK calls, one entry per environment.
// The global one ("area":"os", env 2 when there) is used: the same sign-in for all of them.
typedef struct {
    int ok, app_id, channel_id;
    char game_biz[48], app_key[64], passport_app_id[40], sdk_base[160], account_api[128], combo_login[200], shield_login[200],
        get_fp[200], pre_grant[200], grant[200], email_code[200], email_verify[200], ticket_info[200], package[128], version[48];
} hoyo_config;
static hoyo_config hc;

// the length of the JSON object that starts at p (its { to its }, strings skipped), or 0
static size_t object_len(const char *p) {
    int depth = 0, in_str = 0;
    for (const char *q = p; *q; q++) {
        if (in_str) {
            if (*q == '\\' && q[1]) q++;
            else if (*q == '"') in_str = 0;
        } else if (*q == '"') in_str = 1;
        else if (*q == '{') depth++;
        else if (*q == '}' && --depth == 0) return (size_t)(q - p) + 1;
    }
    return 0;
}
static void cfg_url(const char *entry, const char *key, char *out, size_t room, const char *fallback) {
    if (!json_str(entry, key, out, room) || strncmp(out, "https://", 8)) snprintf(out, room, "%s", fallback);
}
static int hoyo_cfg(void) {
    if (hc.ok) return 1;
    size_t n = 0;
    char *raw = apk_load("assets/server_env_config.json", &n);
    if (!raw) {
        droid_log("hoyo: no assets/server_env_config.json in this game: not a HoYoverse SDK game");
        return 0;
    }
    char *j = malloc(n + 1);
    if (!j) { free(raw); return 0; }
    memcpy(j, raw, n);
    j[n] = 0;
    free(raw);
    const char *pick = NULL;
    for (const char *q = j; (q = strstr(q, "{\"area\":\"os\"")); q++) {
        if (!pick) pick = q;
        if (!strncmp(q + 12, ",\"env\":2,", 9)) { pick = q; break; }
    }
    const size_t len = pick ? object_len(pick) : 0;
    char *e = len ? malloc(len + 1) : NULL;
    if (!e) {
        droid_log("hoyo: server_env_config.json has no global (\"os\") entry");
        free(j);
        return 0;
    }
    memcpy(e, pick, len);
    e[len] = 0;
    free(j);
    hc.app_id = json_int(e, "app_id", 0);
    hc.channel_id = json_int(e, "channel_id", 1);
    json_str(e, "game_key", hc.game_biz, sizeof(hc.game_biz));
    json_str(e, "app_key", hc.app_key, sizeof(hc.app_key));
    json_str(e, "passport_app_id", hc.passport_app_id, sizeof(hc.passport_app_id));
    cfg_url(e, "game_api_domain", hc.account_api, sizeof(hc.account_api), "https://api-account-os.hoyoverse.com");
    cfg_url(e, "comboLogin", hc.combo_login, sizeof(hc.combo_login), "");
    cfg_url(e, "loginUrl", hc.shield_login, sizeof(hc.shield_login), "");
    cfg_url(e, "getFp", hc.get_fp, sizeof(hc.get_fp), "https://sg-public-data-api.hoyoverse.com/device-fp/api/getFp");
    char dflt[200];
    snprintf(dflt, sizeof(dflt), "%s/account/device/api/preGrantByTicket", hc.account_api);
    cfg_url(e, "preGrantByTicket", hc.pre_grant, sizeof(hc.pre_grant), dflt);
    snprintf(dflt, sizeof(dflt), "%s/account/device/api/grant", hc.account_api);
    cfg_url(e, "grant", hc.grant, sizeof(hc.grant), dflt);
    cfg_url(e, "psGetEmailCaptchaOS", hc.email_code, sizeof(hc.email_code),
            "https://sg-public-api.hoyoverse.com/account/ma-verifier/api/createEmailCaptchaByActionTicket");
    cfg_url(e, "psVerifyEmailCaptchaOS", hc.email_verify, sizeof(hc.email_verify),
            "https://sg-public-api.hoyoverse.com/account/ma-verifier/api/verifyActionTicket");
    cfg_url(e, "psGetBindTicketInfoOS", hc.ticket_info, sizeof(hc.ticket_info),
            "https://sg-public-api.hoyoverse.com/account/ma-verifier/api/getActionTicketInfo");
    free(e);
    // the SDK's own base: ".../<game_biz>" (what its combo / passport paths hang from)
    const char *combo = strstr(hc.combo_login, "/combo/");
    if (combo) snprintf(hc.sdk_base, sizeof(hc.sdk_base), "%.*s", (int)(combo - hc.combo_login), hc.combo_login);
    extern const char *java_package;            // jni_impl.c
    extern const char *droid_java_version_name; // jni_impl.c (the manifest's: "7.2.0_48751704_49008628")
    snprintf(hc.package, sizeof(hc.package), "%s", java_package ? java_package : "");
    snprintf(hc.version, sizeof(hc.version), "%s", droid_java_version_name ? droid_java_version_name : "");
    hc.version[strcspn(hc.version, "_ ")] = 0;
    hc.ok = hc.app_id && hc.app_key[0] && hc.game_biz[0] && hc.passport_app_id[0] && hc.sdk_base[0];
    droid_log("hoyo: the game's SDK settings: %s, app %d, channel %d, passport app %s, version %s%s", hc.game_biz, hc.app_id, hc.channel_id,
              hc.passport_app_id, hc.version, hc.ok ? "" : " (incomplete)");
    return hc.ok;
}

// The passport's own key (com.mihoyo.platform.account.oversea.sdk...crypto.RSAUtils, PROD: a
// different, 2048-bit one)
static const char hoyo_passport_key[] = "-----BEGIN PUBLIC KEY-----\n"
                                        "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA4PMS2JVMwBsOIrYWRluY\n"
                                        "wEiFZL7Aphtm9z5Eu/anzJ09nB00uhW+ScrDWFECPwpQto/GlOJYCUwVM/raQpAj\n"
                                        "/xvcjK5tNVzzK94mhk+j9RiQ+aWHaTXmOgurhxSp3YbwlRDvOgcq5yPiTz0+kSeK\n"
                                        "ZJcGeJ95bvJ+hJ/UMP0Zx2qB5PElZmiKvfiNqVUk8A8oxLJdBB5eCpqWV6CUqDKQ\n"
                                        "KSQP4sM0mZvQ1Sr4UcACVcYgYnCbTZMWhJTWkrNXqI8TMomekgny3y+d6NX/cFa6\n"
                                        "6jozFIF4HCX5aW8bp8C8vq2tFvFbleQ/Q3CU56EWWKMrOcpmFtRmC18s9biZBVR/\n"
                                        "8QIDAQAB\n"
                                        "-----END PUBLIC KEY-----\n";
static int hoyo_encrypt_with(const char *key_pem, size_t key_len, const char *text, char *out, size_t room);
// the password RSA'd with the SDK's key (PKCS#1 v1.5), in base64
static int hoyo_encrypt(const char *text, char *out, size_t room) {
    return hoyo_encrypt_with(hoyo_rsa_key, sizeof(hoyo_rsa_key), text, out, room);
}
static int hoyo_encrypt_with(const char *key_pem, size_t key_len, const char *text, char *out, size_t room) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    unsigned char enc[512];
    size_t enc_len = 0, b64_len = 0;
    int rc = drbg_ready() ? 0 : -1;
    if (!rc) rc = mbedtls_pk_parse_public_key(&pk, (const unsigned char *)key_pem, key_len);
    if (!rc) rc = mbedtls_pk_encrypt(&pk, (const unsigned char *)text, strlen(text), enc, &enc_len, sizeof(enc), mbedtls_ctr_drbg_random, &drbg);
    if (!rc) rc = mbedtls_base64_encode((unsigned char *)out, room, &b64_len, enc, enc_len);
    mbedtls_pk_free(&pk);
    if (rc) droid_log("hoyo: the password couldn't be encrypted (%#x)", (unsigned)-rc);
    return rc == 0;
}

static void hex_hmac(const char *key, const char *text, char out[65]) {
    unsigned char mac[32];
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)key, strlen(key),
                    (const unsigned char *)text, strlen(text), mac);
    for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", mac[i]);
}

static const char *hoyo_fp(void);
static char last_verify[2048], last_aigis[2048]; // the last answer's x-rpc-verify / x-rpc-aigis headers
// a POST with the SDK's headers; the answer's body (malloc'd) or NULL
static char *hoyo_post_raw(const char *url, const char *body, int *status, const char *fp);
static const char *hoyo_extra_headers = ""; // (the passport's: its app id)
static int hoyo_client_type = 2;            // x-rpc-client_type: 2 Android (1 PC: a granter try)
static char hoyo_country[16];               // the account's country (the passport's user_info.country)
static char *hoyo_post(const char *url, const char *body, int *status) { return hoyo_post_raw(url, body, status, hoyo_fp()); }
static char *hoyo_post_raw(const char *url, const char *body, int *status, const char *fp) {
    char headers[8192], fp_line[80] = "";
    if (fp && fp[0]) snprintf(fp_line, sizeof(fp_line), "x-rpc-device_fp: %s\r\n", fp);
    snprintf(headers, sizeof(headers),
             "Content-Type: application/json\r\n"
             "%s%s"
             "x-rpc-client_type: %d\r\n"
             "x-rpc-device_id: %s\r\n"
             "x-rpc-device_model: Pixel 5\r\n"
             "x-rpc-device_name: Pixel 5\r\n"
             "x-rpc-sys_version: 11\r\n"
             "x-rpc-channel_id: %d\r\n"
             "x-rpc-game_biz: %s\r\n"
             "x-rpc-language: en\r\n"
             "x-rpc-mdk_version: 2.38.0\r\n"
             "User-Agent: okhttp/4.9.3\r\n",
             hoyo_extra_headers, fp_line, hoyo_client_type, hoyo_device(), hc.channel_id, hc.game_biz);
    https_req r;
    memset(&r, 0, sizeof(r));
    r.method = "POST";
    r.url = url;
    r.headers = headers;
    r.body = body;
    r.body_len = strlen(body);
    https_resp a;
    memset(&a, 0, sizeof(a));
    const int got = https_request(&r, &a);
    {
        char *v = https_head_value(a.head, "x-rpc-verify"), *g = https_head_value(a.head, "x-rpc-aigis");
        snprintf(last_verify, sizeof(last_verify), "%s", v ? v : "");
        snprintf(last_aigis, sizeof(last_aigis), "%s", g ? g : "");
        free(v), free(g);
    }
    if (status) *status = got ? a.status : 0;
    char *text = a.body;
    a.body = NULL;
    https_resp_free(&a);
    if (!got) {
        free(text);
        return NULL;
    }
    return text;
}

// HoYoverse's device fingerprint (its SDK's FingerprintService: /device-fp/api/getFp): an id the
// sign-in sends as x-rpc-device_fp. Without one the sign-in was refused, "-115 The current
// network environment is at risk" (2026-11-27). The device as it is: Sony's Pixel 5,
// Android 11 (what android.os.Build says here too). Kept in hoyo_device_fp.txt.
static const char *hoyo_fp(void) {
    static char fp[32];
    static int asked;
    if (fp[0] || asked) return fp;
    asked = 1;
    char p[512];
    FILE *f = fopen(game_path(p, sizeof(p), "hoyo_device_fp.txt"), "r");
    if (f) {
        if (fgets(fp, sizeof(fp), f)) fp[strcspn(fp, "\r\n")] = 0;
        fclose(f);
        if (strlen(fp) >= 8) return fp;
        fp[0] = 0;
    }
    unsigned char r[24] = { 0 };
    if (drbg_ready()) mbedtls_ctr_drbg_random(&drbg, r, sizeof(r));
    char seed[40], dev16[17], first_fp[14];
    snprintf(seed, sizeof(seed), "%02x%02x%02x%02x-%02x%02x-4%01x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4], r[5],
             r[6] & 15, r[7], (r[8] & 0x3f) | 0x80, r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
    for (int i = 0; i < 8; i++) snprintf(dev16 + i * 2, 3, "%02x", r[16 + i]);
    for (int i = 0; i < 13; i++) first_fp[i] = "0123456789abcdef"[(r[(i + 3) % 24] >> (i & 1 ? 4 : 0)) & 15];
    first_fp[13] = 0;
    const long long now_ms = (long long)time(NULL) * 1000;
    char ext[1600], ext_esc[2000], body[2800];
    snprintf(ext, sizeof(ext),
             "{\"proxyStatus\":0,\"isRoot\":0,\"romCapacity\":\"825\",\"deviceName\":\"Pixel 5\",\"productName\":\"pixelap\","
             "\"romRemain\":\"400\",\"hostname\":\"falcon\",\"screenSize\":\"1440x3600\",\"isTablet\":0,\"aaid\":\"\","
             "\"model\":\"Pixel 5\",\"brand\":\"Google\",\"hardware\":\"a591\",\"deviceType\":\"phone\",\"devId\":\"REL\","
             "\"serialNumber\":\"unknown\",\"sdCapacity\":825000,\"buildTime\":\"1630000000000\",\"buildUser\":\"android-build\","
             "\"simState\":1,\"ramRemain\":\"8000\",\"appUpdateTimeDiff\":%lld,\"deviceInfo\":\"google/falcon/pixelap:11/RP1A/1:user/release-keys\","
             "\"vaid\":\"\",\"buildType\":\"user\",\"sdkVersion\":\"30\",\"ui_mode\":\"UI_MODE_TYPE_NORMAL\",\"isMockLocation\":0,"
             "\"cpuType\":\"arm64-v8a\",\"isAirMode\":0,\"ringMode\":2,\"chargeStatus\":1,\"manufacturer\":\"Google\",\"emulatorStatus\":0,"
             "\"appMemory\":\"4096\",\"osVersion\":\"11\",\"vendor\":\"google\",\"accelerometer\":\"0.0x9.8x0.0\",\"sdRemain\":400000,"
             "\"buildTags\":\"release-keys\",\"packageName\":\"%s\",\"networkType\":\"WiFi\",\"oaid\":\"\","
             "\"debugStatus\":0,\"ramCapacity\":\"16384\",\"magnetometer\":\"0.0x0.0x0.0\",\"display\":\"RP1A\","
             "\"appInstallTimeDiff\":%lld,\"packageVersion\":\"%s\",\"gyroscope\":\"0.0x0.0x0.0\",\"batteryStatus\":100,"
             "\"hasKeyboard\":0,\"board\":\"a591\"}",
             now_ms, hc.package, now_ms, hc.version);
    json_esc(ext, ext_esc, sizeof(ext_esc));
    snprintf(body, sizeof(body),
             "{\"device_id\":\"%s\",\"seed_id\":\"%s\",\"seed_time\":\"%lld\",\"platform\":\"2\",\"device_fp\":\"%s\","
             "\"app_name\":\"%s\",\"ext_fields\":\"%s\",\"hoyolab_device_id\":\"%s\"}",
             dev16, seed, now_ms, first_fp, hc.game_biz, ext_esc, hoyo_device());
    int status = 0;
    char *ans = hoyo_post_raw(hc.get_fp, body, &status, NULL);
    const int rc = json_int(ans, "retcode", -1), code = json_int(ans, "code", -1);
    char got[32] = "";
    json_str(ans, "device_fp", got, sizeof(got));
    droid_log("hoyo: device fingerprint: HTTP %d, retcode %d, code %d%s", status, rc, code, got[0] ? ", got one" : "");
    free(ans);
    if (rc == 0 && code == 200 && strlen(got) >= 8) {
        snprintf(fp, sizeof(fp), "%s", got);
        f = fopen(p, "w");
        if (f) { fprintf(f, "%s\n", fp); fclose(f); }
    }
    return fp;
}

// ---- the steps -------------------------------------------------------------------------------

// the game's session from an account's uid and game token: 1 and open_id / combo_token, or 0.
// Its data as the game's own SDK sends it first (MDKOSModule.onLoginSuccess: uid, token, guest,
// country_code; an Android client), then as genshin.py does (uid, guest, token; a PC client):
// "-107 Channel error" came back without country_code (2026-11-28). Each try is logged.
static int hoyo_granter(const char *uid, const char *token, char *open_id, size_t oroom, char *combo, size_t croom,
                        int *account_type, char *why, size_t wroom) {
    static const struct { int country, client; const char *how; } tries[] = {
        { 1, 2, "as the game's Android SDK (with country_code)" },
        { 0, 2, "without country_code" },
    };
    int ok = 0;
    for (size_t t = 0; t < sizeof(tries) / sizeof(tries[0]) && !ok; t++) {
        if (tries[t].country && !hoyo_country[0]) continue; // (no country known: that try is the next one)
        char data[700], data_esc[900], to_sign[1400], sign[65], body[2200];
        if (tries[t].country)
            snprintf(data, sizeof(data), "{\"uid\":\"%s\",\"token\":\"%s\",\"guest\":false,\"country_code\":\"%s\"}", uid, token, hoyo_country);
        else snprintf(data, sizeof(data), "{\"uid\":\"%s\",\"guest\":false,\"token\":\"%s\"}", uid, token);
        snprintf(to_sign, sizeof(to_sign), "app_id=%d&channel_id=%d&data=%s&device=%s", hc.app_id, hc.channel_id, data, hoyo_device());
        hex_hmac(hc.app_key, to_sign, sign);
        json_esc(data, data_esc, sizeof(data_esc));
        snprintf(body, sizeof(body), "{\"app_id\":%d,\"channel_id\":%d,\"data\":\"%s\",\"device\":\"%s\",\"sign\":\"%s\"}", hc.app_id,
                 hc.channel_id, data_esc, hoyo_device(), sign);
        hoyo_client_type = tries[t].client;
        int status = 0;
        char *ans = hoyo_post(hc.combo_login, body, &status);
        hoyo_client_type = 2;
        memset(data, 0, sizeof(data)), memset(data_esc, 0, sizeof(data_esc)), memset(to_sign, 0, sizeof(to_sign)), memset(body, 0, sizeof(body));
        const int retcode = json_int(ans, "retcode", -1);
        char msg[200] = "";
        json_str(ans, "message", msg, sizeof(msg));
        droid_log("hoyo: game session (granter) %s: HTTP %d, retcode %d %s", tries[t].how, status, retcode, msg);
        ok = retcode == 0 && json_str(ans, "open_id", open_id, oroom) && json_str(ans, "combo_token", combo, croom);
        if (ok && account_type) *account_type = json_int(ans, "account_type", 1);
        if (!ok) snprintf(why, wroom, "%s", msg[0] ? msg : ans ? "the game's login server said no" : "no connection to HoYoverse");
        free(ans);
        if (!ok && retcode != -107) break; // (another answer than the channel's: the next try wouldn't change it)
    }
    return ok;
}

// a new device's e-mail check (HoYoverse sends a code to the account's e-mail): 1 when passed
static int hoyo_device_grant(const char *ticket) {
    char body[900], code[16] = "";
    snprintf(body, sizeof(body),
             "{\"way\":\"Way_Email\",\"action_ticket\":\"%s\",\"device\":{\"device_model\":\"Pixel 5\",\"device_id\":\"%s\","
             "\"client\":2,\"device_name\":\"Pixel 5\"}}",
             ticket, hoyo_device());
    int status = 0;
    char *ans = hoyo_post(hc.pre_grant, body, &status);
    const int rc = json_int(ans, "retcode", -1);
    droid_log("hoyo: new device: verification e-mail asked: HTTP %d, retcode %d", status, rc);
    free(ans);
    if (rc != 0) return 0;
    if (droid_keyboard_ask("HoYoverse sent a code to your e-mail: type it", "", 12, code, sizeof(code)) != 1 || !code[0]) return 0;
    snprintf(body, sizeof(body), "{\"code\":\"%s\",\"ticket\":\"%s\"}", code, ticket);
    ans = hoyo_post(hc.grant, body, &status);
    const int rc2 = json_int(ans, "retcode", -1);
    droid_log("hoyo: new device: code sent: HTTP %d, retcode %d", status, rc2);
    free(ans);
    return rc2 == 0;
}

// A JSON answer's shape for the log: every string value longer than 4 characters as "***" (tokens,
// ids, names never reach the log)
static void log_shape(const char *label, const char *json) {
    char out[1500];
    size_t k = 0;
    int in_str = 0, is_key = 0;
    const char *start = NULL;
    for (const char *p = json ? json : ""; *p && k + 8 < sizeof(out); p++) {
        if (!in_str && *p == '"') {
            in_str = 1;
            start = p + 1;
            const char *q = p + 1;
            while (*q && !(*q == '"' && q[-1] != '\\')) q++;
            const char *after = *q ? q + 1 : q;
            while (*after == ' ') after++;
            is_key = *after == ':';
            continue;
        }
        if (in_str && *p == '"' && p[-1] != '\\') {
            in_str = 0;
            const size_t n = (size_t)(p - start);
            out[k++] = '"';
            if (is_key || n <= 4) { memcpy(out + k, start, n < sizeof(out) - k - 8 ? n : 0); k += n < sizeof(out) - k - 8 ? n : 0; }
            else { memcpy(out + k, "***", 3); k += 3; }
            out[k++] = '"';
            continue;
        }
        if (!in_str) out[k++] = *p;
    }
    out[k] = 0;
    droid_log("hoyo: %s: %.1400s", label, out);
}

// the value of the first "key":"..." string member after the text "after" (nested objects)
static int json_str_after(const char *json, const char *after, const char *key, char *out, size_t room) {
    const char *p = json && after ? strstr(json, after) : json;
    return p ? json_str(p, key, out, room) : 0;
}

// The passport's request sign (RequestUtils.createSign): "t,r,md5(salt=...&t=t&r=r&b=<body>&q=)",
// sent as the DS header; t the time in seconds, r 6 random characters
static void hoyo_ds(const char *body, char *out, size_t room) {
    static const char dict[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    unsigned char rnd[6] = { 0 };
    if (drbg_ready()) mbedtls_ctr_drbg_random(&drbg, rnd, sizeof(rnd));
    char r[7], t[24];
    for (int i = 0; i < 6; i++) r[i] = dict[rnd[i] % (sizeof(dict) - 1)];
    r[6] = 0;
    snprintf(t, sizeof(t), "%lld", (long long)time(NULL));
    size_t n = strlen(body) + 128;
    char *text = malloc(n);
    unsigned char md[16];
    if (!text) { out[0] = 0; return; }
    snprintf(text, n, "salt=IZPgfb0dRPtBeLuFkdDznSZ6f4wWt6y2&t=%s&r=%s&b=%s&q=", t, r, body);
    mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_MD5), (const unsigned char *)text, strlen(text), md);
    free(text);
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02x", md[i]);
    snprintf(out, room, "%s,%s,%s", t, r, hex);
}

// a JSON text with its \" turned into " (a JSON object inside a JSON string, as HoYoverse's
// x-rpc-verify carries its ticket)
static void unescape_json(const char *in, char *out, size_t room) {
    size_t k = 0;
    for (; *in && k + 1 < room; in++) {
        if (in[0] == '\\' && (in[1] == '"' || in[1] == '\\' || in[1] == '/')) in++;
        out[k++] = *in;
    }
    out[k] = 0;
}

// a member's value as JSON text: an object's own text, or a string's (unescaped); 1 when found
static int json_member(const char *json, const char *key, char *out, size_t room) {
    char pat[80];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = json ? strstr(json, pat) : NULL;
    if (!p || room < 4) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == ':') p++;
    if (*p == '"') return json_str(json, key, out, room);
    if (*p != '{') return 0;
    int depth = 0, in_str = 0;
    size_t n = 0;
    for (; *p && n + 2 < room; p++) {
        out[n++] = *p;
        if (in_str) {
            if (*p == '\\' && p[1]) out[n++] = *++p;
            else if (*p == '"') in_str = 0;
            continue;
        }
        if (*p == '"') in_str = 1;
        else if (*p == '{') depth++;
        else if (*p == '}' && --depth == 0) break;
    }
    out[n] = 0;
    return depth == 0;
}

// letters, digits, - _ . only (what goes into the captcha page as it is)
static int plain_token(const char *t) {
    for (; *t; t++)
        if (!isalnum((unsigned char)*t) && *t != '-' && *t != '_' && *t != '.') return 0;
    return 1;
}

// ---- HoYoverse's captcha ---------------------------------------------------------------------
// Its risk check (retcode -3101, message "NA", 2026-11-28) wants a person to solve a Geetest
// puzzle: the answer's x-rpc-aigis header says which (session_id, mmt_type, data: gt, challenge,
// risk_type, use_v4: what the SDK's GeeTestUtils.startGeeTest3 / 4 shows). The user solves it in
// the console's browser (web_check.c); the answer goes back as the SDK sends it
// (startGeeTest$gtCallback.onSuccess): x-rpc-aigis "<session_id>;<base64 of Geetest's answer>",
// on the same request, sent once more.

// The captcha that x-rpc-aigis asks for, solved by the user: *header the x-rpc-aigis to send
// back. 1, or 0 with why.
static int hoyo_captcha(const char *aigis, char *header, size_t room, char *why, size_t wroom) {
    // (room for every value whole: a risk type cut to 47 characters lost the end of its signature
    // and Geetest refused it every time, "illegal risk_type", 2026-11-28; a cut one is refused here)
    char session[256] = "", data[2048] = "", gt[128] = "", challenge[256] = "", risk[512] = "", v4[8] = "", newc[8] = "",
         ok[8] = "";
    json_str(aigis, "session_id", session, sizeof(session));
    const int mmt = json_int(aigis, "mmt_type", 0);
    json_member(aigis, "data", data, sizeof(data));
    json_str(data, "gt", gt, sizeof(gt));
    json_str(data, "challenge", challenge, sizeof(challenge));
    json_str(data, "risk_type", risk, sizeof(risk));
    json_str(data, "use_v4", v4, sizeof(v4));
    json_str(data, "new_captcha", newc, sizeof(newc));
    json_str(data, "success", ok, sizeof(ok));
    const int use_v4 = !strcmp(v4, "true") || !strcmp(v4, "1");
    droid_log("hoyo: captcha asked: mmt_type %d, Geetest %d", mmt, use_v4 ? 4 : 3);
    log_shape("captcha (x-rpc-aigis)", aigis);
    log_shape("captcha data", data);
    if (!session[0] || !plain_token(session)) {
        snprintf(why, wroom, "HoYoverse's captcha couldn't be read (see the log)");
        return 0;
    }
    if (strlen(session) + 1 >= sizeof(session) || strlen(gt) + 1 >= sizeof(gt) || strlen(challenge) + 1 >= sizeof(challenge) ||
        strlen(risk) + 1 >= sizeof(risk)) {
        droid_log("hoyo: captcha: a value longer than its room (session %u, gt %u, challenge %u, risk %u)", (unsigned)strlen(session),
                  (unsigned)strlen(gt), (unsigned)strlen(challenge), (unsigned)strlen(risk));
        snprintf(why, wroom, "HoYoverse's captcha couldn't be read whole (see the log)");
        return 0;
    }
    char info[400], answer[2048];
    snprintf(info, sizeof(info), "{\"session_id\":\"%s\"}", session); // (AigisEntity.getSessionIdJsonString: its userInfo)
    const geetest_ask q = { .v4 = use_v4,
                            .gt = gt,
                            .challenge = challenge,
                            .risk_type = risk,
                            .user_info = info,
                            .new_captcha = strcmp(newc, "false") && strcmp(newc, "0"),
                            .success = strcmp(ok, "0") != 0,
                            .api_server_v3 = "api-na.geetest.com",
                            .who = "HoYoverse" };
    const int solved = droid_geetest(&q, answer, sizeof(answer), why, wroom);
    if (solved != 1) return solved; // (-1: expired, a new one is asked for; 0: failed)
    unsigned char b64[2900];
    size_t blen = 0;
    if (mbedtls_base64_encode(b64, sizeof(b64), &blen, (const unsigned char *)answer, strlen(answer)) ||
        strlen(session) + 1 + blen + 1 > room) {
        snprintf(why, wroom, "the puzzle's answer was too long");
        return 0;
    }
    snprintf(header, room, "%s;%s", session, (const char *)b64);
    return 1;
}

// ---- the passport's requests -----------------------------------------------------------------

// A passport / verifier request as the SDK sends it: its common headers (PorteOSInfo
// .updateCommonHeader: its app id, sdk_version 2.3.0, the device's Android version, Geetest 4
// welcome), the DS sign, a ticket from an earlier answer (x-rpc-verify). When HoYoverse asks for
// its captcha, the user solves it and the request goes once more with the answer. The answer's
// body (malloc'd) with *retcode, or NULL with why.
static const char *porte_cookie = ""; // (the token exchange's Cookie header, while it runs)
static char *porte_post(const char *url, const char *body, const char *verify, const char *label, int *retcode, char *why, size_t wroom) {
    char aigis[3200] = "";
    *retcode = -1;
    // (a puzzle that expired before it was solved: the request again, without an answer, for a
    // new one; Geetest refused HoYoverse's after a few minutes, "illegal risk_type", 2026-11-28)
    int expiries = 0;
    for (int round = 0; round < 6; round++) {
        char ds[96], extra[6400];
        hoyo_ds(body, ds, sizeof(ds));
        int k = snprintf(extra, sizeof(extra),
                         "x-rpc-app_id: %s\r\nx-rpc-sdk_version: 2.3.0\r\nx-rpc-app_version: %s\r\n"
                         "x-rpc-package_name: %s\r\nx-rpc-device_os: 11\r\nx-rpc-aigis_v4: true\r\nDS: %s\r\n",
                         hc.passport_app_id, hc.version, hc.package, ds);
        if (verify && verify[0] && k < (int)sizeof(extra)) k += snprintf(extra + k, sizeof(extra) - (size_t)k, "x-rpc-verify: %s\r\n", verify);
        if (porte_cookie[0] && k < (int)sizeof(extra)) k += snprintf(extra + k, sizeof(extra) - (size_t)k, "Cookie: %s\r\n", porte_cookie);
        if (aigis[0] && k < (int)sizeof(extra)) k += snprintf(extra + k, sizeof(extra) - (size_t)k, "x-rpc-aigis: %s\r\n", aigis);
        hoyo_extra_headers = extra;
        int status = 0;
        char *ans = hoyo_post(url, body, &status);
        hoyo_extra_headers = "";
        const int rc = json_int(ans, "retcode", -1);
        char msg[200] = "";
        json_str(ans, "message", msg, sizeof(msg));
        droid_log("hoyo: %s: HTTP %d, retcode %d %s%s", label, status, rc, msg, aigis[0] ? " (with the puzzle's answer)" : "");
        if (!ans) {
            snprintf(why, wroom, "no connection to HoYoverse");
            return NULL;
        }
        if (rc == -3101 && round < 5) { // its captcha
            if (!last_aigis[0]) {
                free(ans);
                *retcode = rc;
                snprintf(why, wroom, "HoYoverse asked for its captcha but sent none");
                return NULL;
            }
            char asked[sizeof(last_aigis)];
            snprintf(asked, sizeof(asked), "%s", last_aigis);
            free(ans);
            const int solved = hoyo_captcha(asked, aigis, sizeof(aigis), why, wroom);
            if (solved == -1 && ++expiries <= 2) {
                aigis[0] = 0;
                continue;
            }
            if (solved != 1) {
                *retcode = rc;
                return NULL;
            }
            continue;
        }
        *retcode = rc;
        return ans;
    }
    snprintf(why, wroom, "HoYoverse kept asking for its captcha");
    *retcode = -3101;
    return NULL;
}

// A new device's check (passport: -3239 "You are logging in on a new device"), as HoYoverse's own
// page does it (account.hoyoverse.com login-platform #/security-verification, what the SDK opens):
//   getActionTicketInfo: the ticket's state (captcha_sent: a code already on its way)
//   createEmailCaptchaByActionTicket: the code e-mailed, only when none is (too frequent: the one
//     already sent is used, no new one)
//   verifyActionTicket: action_type, action_ticket, email_captcha, verify_method_combination
//     {verify_methods: [2]} (2: e-mail)
// The code is asked where the user is: on the puzzle's page when it is open, else the console's
// keyboard; a wrong one is typed again (the same e-mail, no new code). verify: the answer's
// x-rpc-verify as it came. 1 when verified.
int droid_page_ask(const char *prompt, char *out, size_t room, int seconds); // web_check.c
static int hoyo_new_device(const char *verify, char *why, size_t wroom) {
    char plain[2048], ticket[600] = "", ticket_esc[700], body[1400], code[40] = "", code_esc[100], msg[200] = "";
    unescape_json(verify, plain, sizeof(plain));
    if (!json_str(plain, "ticket", ticket, sizeof(ticket)) || !ticket[0]) {
        log_shape("new device: x-rpc-verify", plain);
        snprintf(why, wroom, "HoYoverse asked to verify this new device, but its ticket wasn't readable (see the log)");
        return 0;
    }
    json_esc(ticket, ticket_esc, sizeof(ticket_esc));
    int rc = -1, sent = 0;
    // the ticket's state
    snprintf(body, sizeof(body), "{\"action_type\":\"verify_for_component\",\"action_ticket\":\"%s\"}", ticket_esc);
    char *ans = porte_post(hc.ticket_info, body, NULL, "new device: the ticket's state", &rc, why, wroom);
    if (ans) {
        char v[16] = "", t2[600] = "";
        log_shape("new device: the ticket", ans);
        if (rc == 0) {
            sent = json_str(ans, "captcha_sent", v, sizeof(v)) && !strcmp(v, "true");
            if (json_str(ans, "action_ticket", t2, sizeof(t2)) && t2[0] && strcmp(t2, ticket)) { // (renewed: the page takes the new one)
                snprintf(ticket, sizeof(ticket), "%s", t2);
                json_esc(ticket, ticket_esc, sizeof(ticket_esc));
            }
        }
        free(ans);
    }
    if (!sent) {
        snprintf(body, sizeof(body), "{\"action_type\":\"verify_for_component\",\"action_ticket\":\"%s\"}", ticket_esc);
        ans = porte_post(hc.email_code, body, NULL, "new device: e-mail code asked", &rc, why, wroom);
        if (!ans) return 0;
        json_str(ans, "message", msg, sizeof(msg));
        free(ans);
        if (rc == -3206) droid_log("hoyo: new device: a code was sent a moment ago: that one is asked for (no new e-mail)");
        else if (rc != 0) {
            snprintf(why, wroom, "HoYoverse didn't send the code: %s", msg[0] ? msg : "no answer");
            return 0;
        }
    } else {
        droid_log("hoyo: new device: a code is already on its way: no new e-mail");
    }
    for (int attempt = 0; attempt < 4; attempt++) {
        const char *prompt = attempt ? "That code wasn't taken. The code in HoYoverse's newest e-mail:"
                                     : "The code HoYoverse sent to your e-mail (its newest e-mail):";
        code[0] = 0;
        int got = droid_page_ask(prompt, code, sizeof(code), 600);
        if (got < 0) { // (no page open: the console's keyboard)
            droid_show(attempt ? "That code wasn't taken: type the code from HoYoverse's newest e-mail"
                               : "HoYoverse sent a code to your e-mail: type it in the keyboard that opens now");
            got = droid_keyboard_ask(attempt ? "Code again (HoYoverse's newest e-mail)" : "Code from HoYoverse's e-mail", "", 12, code,
                                     sizeof(code)) == 1;
        } else {
            droid_show(attempt ? "That code wasn't taken: type it again on the page" : "Type the code from your e-mail on the page");
        }
        if (got != 1 || !code[0]) {
            snprintf(why, wroom, "sign-in cancelled");
            return 0;
        }
        json_esc(code, code_esc, sizeof(code_esc));
        // (as HoYoverse's page does it for a chosen method: verifyActionTicketPartly, verify_method 2;
        // verifyActionTicket answered -3001 with verify_method and 1500 with
        // verify_method_combination, 2026-11-28)
        snprintf(body, sizeof(body),
                 "{\"action_type\":\"verify_for_component\",\"action_ticket\":\"%s\",\"email_captcha\":\"%s\",\"verify_method\":2}",
                 ticket_esc, code_esc);
        memset(code, 0, sizeof(code));
        memset(code_esc, 0, sizeof(code_esc));
        char partly[240];
        snprintf(partly, sizeof(partly), "%s", hc.email_verify);
        char *slash = strrchr(partly, '/');
        if (slash) snprintf(slash + 1, sizeof(partly) - (size_t)(slash + 1 - partly), "verifyActionTicketPartly");
        ans = porte_post(partly, body, NULL, "new device: code checked", &rc, why, wroom);
        memset(body, 0, sizeof(body));
        if (!ans) return 0;
        msg[0] = 0;
        json_str(ans, "message", msg, sizeof(msg));
        free(ans);
        if (rc == 0) {
            droid_show("E-mail code taken: signing in...");
            // (the ticket's state after it, for the log: verified)
            snprintf(body, sizeof(body), "{\"action_type\":\"verify_for_component\",\"action_ticket\":\"%s\"}", ticket_esc);
            int rc2 = -1;
            char why2[200] = "", *st = porte_post(hc.ticket_info, body, NULL, "new device: the ticket after the code", &rc2, why2, sizeof(why2));
            if (st) {
                char status[40] = "";
                json_str(st, "status", status, sizeof(status));
                droid_log("hoyo: new device: the ticket is now %s", status[0] ? status : "(no status)");
                free(st);
            }
            return 1;
        }
        if (rc == -3001 || rc == -3101) break; // (the request itself, or a captcha: not the code)
        droid_log("hoyo: new device: the code wasn't taken (retcode %d): asked again", rc);
    }
    snprintf(why, wroom, "the e-mail code wasn't accepted: %s", msg[0] ? msg : "no answer");
    return 0;
}

// The game's token (type 4) from an stoken (TokenManager.getBySToken): POST
// <sdk>/account/ma-passport/token/getBySToken {"dst_token_types":[4]}, the stoken in a Cookie
// ("stoken=<v2_...>;mid=<mid>", or "stoken=<v1>;stuid=<aid>": RequestUtils.createCookieHeader).
// 1 with *token, or 0 with why.
static char hoyo_stoken[512], hoyo_mid[96]; // the last sign-in's (kept with it: hoyo_account.txt)
static int hoyo_game_token(const char *aid, const char *mid, const char *stoken, char *token, size_t troom, char *why, size_t wroom) {
    char cookie[800], url[260];
    if (!strncmp(stoken, "v2_", 3) && mid && mid[0]) snprintf(cookie, sizeof(cookie), "stoken=%s;mid=%s", stoken, mid);
    else snprintf(cookie, sizeof(cookie), "stoken=%s;stuid=%s", stoken, aid);
    snprintf(url, sizeof(url), "%s/account/ma-passport/token/getBySToken", hc.sdk_base);
    porte_cookie = cookie;
    int rc = -1;
    char *ans = porte_post(url, "{\"dst_token_types\":[4]}", NULL, "the game's token from the stoken", &rc, why, wroom);
    porte_cookie = "";
    memset(cookie, 0, sizeof(cookie));
    if (!ans) return 0;
    log_shape("the game's token answer", ans);
    char msg[200] = "";
    json_str(ans, "message", msg, sizeof(msg));
    const int ok = rc == 0 && json_str_after(ans, "\"token_type\":4", "token", token, troom) && token[0] && token[0] != '{';
    free(ans);
    if (!ok) snprintf(why, wroom, "HoYoverse didn't give the game's token: %s", msg[0] ? msg : "no answer");
    return ok;
}

// The passport sign-in, the SDK's own default (its package_config: "default_passport"):
// .../account/ma-passport/api/appLoginByPassword with the game's passport app id (its
// server_env_config: passport_app_id), e-mail and password both RSA'd. A new device's e-mail
// check, then the sign-in once more with its ticket (x-rpc-verify, as HoYoverse gave it). 1, or
// 0 with why; *retcode_out the last retcode (-1: no answer at all).
static int hoyo_passport(const char *email, const char *password, char *uid, size_t uroom, char *token, size_t troom, char *why,
                         size_t wroom, int *retcode_out) {
    char enc_a[700], enc_p[700], body[1600], verify[2048] = "";
    if (retcode_out) *retcode_out = -1;
    if (!hoyo_encrypt_with(hoyo_passport_key, sizeof(hoyo_passport_key), email, enc_a, sizeof(enc_a)) ||
        !hoyo_encrypt_with(hoyo_passport_key, sizeof(hoyo_passport_key), password, enc_p, sizeof(enc_p))) {
        snprintf(why, wroom, "the sign-in couldn't be encrypted");
        return 0;
    }
    snprintf(body, sizeof(body), "{\"account\":\"%s\",\"password\":\"%s\"}", enc_a, enc_p);
    char url[240];
    snprintf(url, sizeof(url), "%s/account/ma-passport/api/appLoginByPassword", hc.sdk_base);
    for (int round = 0; round < 2; round++) {
        int retcode = -1;
        char *ans = porte_post(url, body, verify, "passport sign-in", &retcode, why, wroom);
        if (retcode_out) *retcode_out = retcode;
        if (!ans) return 0;
        log_shape("passport answer", ans);
        if (retcode == -3239 && round == 0) { // a new device: the e-mail check, then once more
            free(ans);
            if (!last_verify[0]) {
                snprintf(why, wroom, "HoYoverse asked to verify this new device, with no ticket");
                return 0;
            }
            snprintf(verify, sizeof(verify), "%s", last_verify);
            if (!hoyo_new_device(verify, why, wroom)) return 0;
            continue;
        }
        char msg[200] = "";
        json_str(ans, "message", msg, sizeof(msg));
        int ok = 0;
        if (retcode == 0) {
            // the account id, and its token: "token":{"token_type":N,"token":"..."} (the value inside,
            // not the object: that one went to the game's server once, -109, 2026-11-28). Type 4 is
            // the game's token; type 1 an stoken, exchanged for it as the SDK does
            char type[8] = "", tok[512] = "", mid[96] = "";
            const int has_id = json_str(ans, "aid", uid, uroom) || json_str(ans, "account_id", uid, uroom);
            json_str(ans, "mid", mid, sizeof(mid));
            json_str(ans, "country", hoyo_country, sizeof(hoyo_country));
            json_str_after(ans, "\"token\":{", "token_type", type, sizeof(type));
            const int has_tok = json_str_after(ans, "\"token_type\":", "token", tok, sizeof(tok)) && tok[0] && tok[0] != '{';
            droid_log("hoyo: passport: token type %s (%u characters)", type[0] ? type : "?", (unsigned)strlen(tok));
            if (!has_id || !has_tok) {
                snprintf(why, wroom, "HoYoverse's answer had no token (see the log's passport answer)");
            } else if (!strcmp(type, "4")) {
                snprintf(token, troom, "%s", tok);
                ok = 1;
            } else {
                snprintf(hoyo_stoken, sizeof(hoyo_stoken), "%s", tok);
                snprintf(hoyo_mid, sizeof(hoyo_mid), "%s", mid);
                // (the game's session takes the stoken itself: porteos.AccountManager.toAccountEntity)
                snprintf(token, troom, "%s", tok);
                ok = strlen(tok) < troom;
                if (!ok) snprintf(why, wroom, "HoYoverse's token was longer than its room");
            }
            memset(tok, 0, sizeof(tok));
        } else {
            snprintf(why, wroom, "%s", msg[0] ? msg : "HoYoverse said no");
        }
        free(ans);
        return ok;
    }
    snprintf(why, wroom, "the sign-in didn't finish");
    return 0;
}

// the account: uid and game token from an e-mail and password; 1, or 0 with why
static int hoyo_account(const char *email, const char *password, char *uid, size_t uroom, char *token, size_t troom, char *why,
                        size_t wroom) {
    char enc[400], email_esc[300], body[1200];
    if (!hoyo_encrypt(password, enc, sizeof(enc))) {
        snprintf(why, wroom, "the password couldn't be encrypted");
        return 0;
    }
    json_esc(email, email_esc, sizeof(email_esc));
    snprintf(body, sizeof(body), "{\"account\":\"%s\",\"password\":\"%s\",\"is_crypto\":true}", email_esc, enc);
    for (int attempt = 0; attempt < 2; attempt++) {
        int status = 0;
        if (!hc.shield_login[0]) break;
        char *ans = hoyo_post(hc.shield_login, body, &status);
        const int retcode = json_int(ans, "retcode", -1);
        char msg[200] = "", grant[16] = "", ticket[200] = "";
        json_str(ans, "message", msg, sizeof(msg));
        json_str(ans, "device_grant_required", grant, sizeof(grant));
        json_str(ans, "device_grant_ticket", ticket, sizeof(ticket));
        droid_log("hoyo: account sign-in: HTTP %d, retcode %d %s%s", status, retcode, msg, !strcmp(grant, "true") ? " (new device: e-mail check)" : "");
        if (retcode == 0 && !strcmp(grant, "true") && ticket[0] && attempt == 0) {
            free(ans);
            if (!hoyo_device_grant(ticket)) {
                snprintf(why, wroom, "the e-mail check of this new device didn't pass");
                return 0;
            }
            continue; // signed in again, now from a known device
        }
        int ok = retcode == 0 && json_str(ans, "uid", uid, uroom) && json_str(ans, "token", token, troom);
        if (!ok) {
            if (retcode == -115)
                snprintf(why, wroom, "HoYoverse refused: \"%s\" (its risk check). Try again in a while, or from the phone's hotspot", msg);
            else if (retcode == -3101 || strstr(ans ? ans : "", "aigis"))
                snprintf(why, wroom, "HoYoverse asks for a captcha (its risk check), which can't be shown here. Try again later");
            else snprintf(why, wroom, "%s", msg[0] ? msg : ans ? "HoYoverse said no" : "no connection to HoYoverse");
        }
        free(ans);
        return ok;
    }
    snprintf(why, wroom, "the sign-in didn't finish");
    return 0;
}

// ---- the whole sign-in -----------------------------------------------------------------------

// The game's session for a signed-in account: with its token as the SDK passes it (the stoken),
// then, only if that is refused, with the game token made from the stoken. *token: the one that
// worked (kept with the sign-in).
static int hoyo_session(const char *uid, char *token, size_t troom, char *open_id, size_t oroom, char *combo, size_t croom,
                        int *account_type, char *why, size_t wroom) {
    if (token[0] && hoyo_granter(uid, token, open_id, oroom, combo, croom, account_type, why, wroom)) return 1;
    if (hoyo_stoken[0] && strcmp(token, hoyo_stoken) && strlen(hoyo_stoken) < troom) {
        snprintf(token, troom, "%s", hoyo_stoken);
        if (hoyo_granter(uid, token, open_id, oroom, combo, croom, account_type, why, wroom)) return 1;
    }
    char game[300] = "";
    if (hoyo_stoken[0] && hoyo_game_token(uid, hoyo_mid, hoyo_stoken, game, sizeof(game), why, wroom) &&
        hoyo_granter(uid, game, open_id, oroom, combo, croom, account_type, why, wroom)) {
        snprintf(token, troom, "%s", game);
        return 1;
    }
    return 0;
}

// The account's name as the game shows it on its start screen ("ab****yz@mail.com", as the phone
// SDK masks it): kept masked only (hoyo_name.txt), made from the e-mail at its sign-in. ("Traveler"
// stood there before: the user took it for a sign-in into someone else's account, 2026-11-29)
static char hoyo_masked[200];
static void hoyo_mask_keep(const char *email) {
    const char *at = strchr(email, '@');
    const size_t local = at ? (size_t)(at - email) : strlen(email);
    char m[200];
    if (local <= 4) snprintf(m, sizeof m, "%.1s****%s", email, at ? at : "");
    else snprintf(m, sizeof m, "%.2s****%.2s%s", email, email + local - 2, at ? at : "");
    snprintf(hoyo_masked, sizeof hoyo_masked, "%s", m);
    char p[512];
    FILE *f = fopen(game_path(p, sizeof(p), "hoyo_name.txt"), "w");
    if (f) {
        fprintf(f, "%s\n", m);
        fclose(f);
    }
}
const char *hoyo_asterisk_name(void) { // NULL: not known (signed in before it was kept)
    if (!hoyo_masked[0]) {
        char p[512];
        FILE *f = fopen(game_path(p, sizeof(p), "hoyo_name.txt"), "r");
        if (f) {
            if (fgets(hoyo_masked, sizeof hoyo_masked, f)) hoyo_masked[strcspn(hoyo_masked, "\r\n")] = 0;
            fclose(f);
        }
    }
    return hoyo_masked[0] ? hoyo_masked : NULL;
}

// The sign-in kept in the game's folder (hoyo_account.txt): uid, the game's token, and the stoken
// it came from with its mid and the account's country - no password
static void hoyo_keep(const char *uid, const char *token) {
    char p[512];
    FILE *f = fopen(game_path(p, sizeof(p), "hoyo_account.txt"), "w");
    if (!f) return;
    fprintf(f, "%s\n%s\n", uid, token);
    if (hoyo_stoken[0]) fprintf(f, "%s\n%s\n%s\n", hoyo_mid, hoyo_stoken, hoyo_country);
    fclose(f);
}

// The login_login result the game takes (as the SDK's InvokeResult: ret, msg, data = its
// ComboLoginResponseEntity.toResponseMap()), into out. 1 when signed in.
int hoyo_login(char *out, size_t room) {
    char p[512], uid[64] = "", token[600] = "", open_id[64] = "", combo[256] = "", why[300] = "";
    int account_type = 1, ok = 0;
    if (!hoyo_cfg()) {
        snprintf(out, room, "{\"ret\":-103,\"msg\":\"This game's HoYoverse settings weren't found (assets/server_env_config.json)\"}");
        droid_show("This game's HoYoverse settings weren't found: sign-in not possible here");
        return 0;
    }
    // a sign-in kept from before: straight to the game's session
    FILE *f = fopen(game_path(p, sizeof(p), "hoyo_account.txt"), "r");
    if (f) {
        if (fgets(uid, sizeof(uid), f) && fgets(token, sizeof(token), f)) {
            uid[strcspn(uid, "\r\n")] = 0;
            token[strcspn(token, "\r\n")] = 0;
            if (fgets(hoyo_mid, sizeof(hoyo_mid), f) && fgets(hoyo_stoken, sizeof(hoyo_stoken), f)) {
                hoyo_mid[strcspn(hoyo_mid, "\r\n")] = 0;
                hoyo_stoken[strcspn(hoyo_stoken, "\r\n")] = 0;
                if (fgets(hoyo_country, sizeof(hoyo_country), f)) hoyo_country[strcspn(hoyo_country, "\r\n")] = 0;
            } else hoyo_mid[0] = hoyo_stoken[0] = 0;
            ok = uid[0] && (token[0] || hoyo_stoken[0]) &&
                 hoyo_session(uid, token, sizeof(token), open_id, sizeof(open_id), combo, sizeof(combo), &account_type, why, sizeof(why));
            droid_log("hoyo: the kept sign-in: %s", ok ? "still good" : "no longer good, asked again");
        }
        fclose(f);
    }
    for (int tries = 0; !ok && tries < 3; tries++) {
        char email[160] = "", password[160] = "";
        const int k = droid_keyboard_ask(tries ? "Sign-in failed. HoYoverse account (e-mail)" : "HoYoverse account (e-mail)", "", 128,
                                         email, sizeof(email));
        if (k < 0) { // no keyboard on this console: the account from a file the user put in the game's folder
            FILE *lf = fopen(game_path(p, sizeof(p), "hoyo_login.txt"), "r");
            if (lf) {
                if (fgets(email, sizeof(email), lf)) email[strcspn(email, "\r\n")] = 0;
                if (fgets(password, sizeof(password), lf)) password[strcspn(password, "\r\n")] = 0;
                fclose(lf);
                unlink(p); // (read once: the password isn't left there)
                droid_log("hoyo: no keyboard: the account from hoyo_login.txt (deleted now)");
            }
            if (!email[0] || !password[0]) {
                snprintf(why, sizeof(why), "No keyboard here: put your HoYoverse e-mail and password (2 lines) in hoyo_login.txt in %s, then open the game again", game_dir);
                break;
            }
        } else if (k != 1 || !email[0]) {
            snprintf(why, sizeof(why), "sign-in cancelled");
            break;
        } else if (strchr(email, '@') && !strchr(strchr(email, '@'), '.')) {
            // an e-mail with nothing after its domain's name ("name@gmail"): HoYoverse answers
            // "-3002 Invalid account format" (2026-11-27). Asked again, saying why.
            droid_show("That e-mail has no ending (like .com): type it whole, e.g. name@gmail.com");
            continue;
        } else if (droid_keyboard_ask("HoYoverse password", "", 64, password, sizeof(password)) != 1 || !password[0]) {
            snprintf(why, sizeof(why), "sign-in cancelled");
            break;
        }
        int prc = 0;
        int signed_in = hoyo_passport(email, password, uid, sizeof(uid), token, sizeof(token), why, sizeof(why), &prc);
        // the older way only when the passport gave no answer at all: its own answers are the ones
        // to show (its "-115 network environment at risk" had hidden the passport's real one, "new
        // device: verify", 2026-11-27)
        if (!signed_in && prc == -1)
            signed_in = hoyo_account(email, password, uid, sizeof(uid), token, sizeof(token), why, sizeof(why));
        if (signed_in) hoyo_keep(uid, token); // (kept now: a failed session next doesn't cost a new sign-in)
        if (signed_in) hoyo_mask_keep(email);
        ok = signed_in && hoyo_session(uid, token, sizeof(token), open_id, sizeof(open_id), combo, sizeof(combo), &account_type, why, sizeof(why));
        memset(password, 0, sizeof(password));
        if (!ok) droid_show(why); // (the reason on screen, then the keyboard again)
    }
    if (!ok) {
        droid_log("hoyo: not signed in: %s", why);
        droid_show(why);
        char esc[400];
        json_esc(why, esc, sizeof(esc));
        snprintf(out, room, "{\"ret\":-103,\"msg\":\"%s\"}", esc);
        return 0;
    }
    hoyo_keep(uid, token);
    droid_log("hoyo: signed in (the game's session given to it)");
    snprintf(out, room,
             "{\"ret\":0,\"msg\":\"\",\"data\":{\"app_id\":%d,\"channel_id\":%d,\"channel_token\":\"%s\",\"account_type\":%d,"
             "\"open_id\":\"%s\",\"combo_token\":\"%s\",\"device_id\":\"%s\",\"guest\":false,\"is_new_register\":false,"
             "\"login_method\":\"email\"}}",
             hc.app_id, hc.channel_id, token, account_type, open_id, combo, hoyo_device());
    return 1;
}
