#include <stdint.h>
#include "rbx_webview.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t json_unescape_str(const char *p, char *out, size_t out_sz) {
    size_t n = 0;
    while (*p && *p != '"') {
        unsigned char ch = (unsigned char)*p++;
        if (ch == '\\') {
            if (!*p) break;
            char esc = *p++;
            switch (esc) {
            case '"': case '\\': case '/': ch = (unsigned char)esc; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u': {
                int h0 = p[0] ? hex_val((unsigned char)p[0]) : -1;
                int h1 = p[1] ? hex_val((unsigned char)p[1]) : -1;
                int h2 = p[2] ? hex_val((unsigned char)p[2]) : -1;
                int h3 = p[3] ? hex_val((unsigned char)p[3]) : -1;
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    int code = (h0 << 12) | (h1 << 8) | (h2 << 4) | h3;
                    p += 4;
                    ch = (code > 0 && code < 0x80) ? (unsigned char)code : '?';
                } else {
                    ch = 'u';
                }
                break;
            }
            default: ch = (unsigned char)esc; break;
            }
        }
        if (out_sz > 0 && n + 1 < out_sz) out[n++] = (char)ch;
    }
    if (out_sz > 0) out[n] = '\0';
    return n;
}

static const char *skip_json_string(const char *p) {
    if (*p != '"') return p;
    p++;
    while (*p) {
        if (*p == '\\' && p[1]) {
            p += 2;
            continue;
        }
        if (*p == '"') return p + 1;
        p++;
    }
    return p;
}

int rbx_wv_json_get_str(const char *json, const char *key, char *out, size_t out_sz) {
    if (!json || !key || !key[0] || !out || out_sz == 0) return 0;
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = json;
    while (*p) {
        if (*p != '"') {
            p++;
            continue;
        }
        const char *q_end = skip_json_string(p);
        if ((size_t)(q_end - p) == klen + 2 && memcmp(p + 1, key, klen) == 0 && q_end[-1] == '"') {
            const char *c = q_end;
            while (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n') c++;
            if (*c == ':') {
                c++;
                while (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n') c++;
                if (*c == '"') {
                    json_unescape_str(c + 1, out, out_sz);
                    return 1;
                }
                return 0;
            }
        }
        p = q_end;
    }
    return 0;
}

int rbx_wv_query_param(const char *url, const char *param, char *out, size_t out_sz) {
    if (!url || !param || !param[0] || !out || out_sz == 0) return 0;
    out[0] = '\0';
    const char *q = strchr(url, '?');
    if (!q) return 0;
    q++;
    const char *frag = strchr(q, '#');
    size_t plen = strlen(param);

    while (*q && (!frag || q < frag)) {
        const char *amp = strchr(q, '&');
        const char *end = (amp && (!frag || amp < frag)) ? amp : (frag ? frag : q + strlen(q));
        if ((size_t)(end - q) > plen && memcmp(q, param, plen) == 0 && q[plen] == '=') {
            const char *v = q + plen + 1;
            size_t n = 0;
            while (v < end && n + 1 < out_sz) {
                if (*v == '%' && v + 2 < end) {
                    int hi = hex_val((unsigned char)v[1]);
                    int lo = hex_val((unsigned char)v[2]);
                    if (hi >= 0 && lo >= 0) {
                        out[n++] = (char)((hi << 4) | lo);
                        v += 3;
                        continue;
                    }
                } else if (*v == '+') {
                    out[n++] = ' ';
                    v++;
                    continue;
                }
                out[n++] = *v++;
            }
            out[n] = '\0';
            return 1;
        }
        if (!amp || (frag && amp >= frag)) break;
        q = amp + 1;
    }
    return 0;
}

int rbx_wv_is_allowed_url(const char *url) {
    if (!url) return 0;
    if (strncmp(url, "https://", 8) != 0) return 0;
    const char *host = url + 8;
    const char *p = host;
    while (*p && *p != '/' && *p != '?' && *p != '#' && *p != ':') {
        unsigned char c = (unsigned char)*p;
        if (c == '@' || c <= 0x20 || c >= 0x7f || c == '\\') return 0;
        p++;
    }
    size_t hlen = (size_t)(p - host);
    if (hlen == 0 || hlen > 253) return 0;
    for (const char *s = p; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c <= 0x20 || c >= 0x7f || c == '"' || c == '\\') return 0;
    }

    char lower[256];
    for (size_t i = 0; i < hlen; i++) lower[i] = (char)tolower((unsigned char)host[i]);
    lower[hlen] = '\0';

    if (strcmp(lower, "roblox.com") == 0) return 1;
    if (hlen > 11 && strcmp(lower + hlen - 11, ".roblox.com") == 0 && lower[hlen - 12] != '.') return 1;
    return 0;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static int b64_decode_str(const char *src, size_t src_len, char *out, size_t out_sz) {
    if (!src || !out || out_sz == 0) return 0;
    size_t out_len = 0;
    uint32_t acc = 0;
    int bits = 0;
    int pad_seen = 0;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') {
            pad_seen = 1;
            continue;
        }
        if (pad_seen) return 0;
        int v = b64_val(c);
        if (v < 0) return 0;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_len + 1 >= out_sz) return 0;
            out[out_len++] = (char)((acc >> bits) & 0xff);
        }
    }
    if (out_len == 0) return 0;
    out[out_len] = '\0';
    return 1;
}

static void sanitize_metadata_json(char *meta, size_t meta_sz) {
    if (!meta || meta_sz < 3) return;
    const char *s = meta;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    char b64_buf[2048];
    if (len > 0 && s[0] != '{') {
        if (!b64_decode_str(s, len, b64_buf, sizeof(b64_buf))) {
            snprintf(meta, meta_sz, "{}");
            return;
        }
        s = b64_buf;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        len = strlen(s);
        while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
            len--;
        }
    }
    if (len < 2 || s[0] != '{' || s[len - 1] != '}' || len >= meta_sz) {
        snprintf(meta, meta_sz, "{}");
        return;
    }
    int depth = 0, in_str = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') {
            snprintf(meta, meta_sz, "{}");
            return;
        }
        if (in_str) {
            if (c == '\\' && i + 1 < len) {
                i++;
                continue;
            }
            if (c == '"') in_str = 0;
        } else {
            if (c == '"') in_str = 1;
            else if (c == '{') depth++;
            else if (c == '}') {
                depth--;
                if (depth < 0 || (depth == 0 && i + 1 < len)) {
                    snprintf(meta, meta_sz, "{}");
                    return;
                }
            }
        }
    }
    if (depth != 0 || in_str) {
        snprintf(meta, meta_sz, "{}");
        return;
    }
    if (s != meta) memmove(meta, s, len);
    meta[len] = '\0';
}

static void populate_challenge_fields(rbx_wv_challenge_info *info) {
    const char *u = info->url;
    info->is_challenge = (strstr(u, "/challenge/") != NULL || strstr(u, "/captcha/") != NULL ||
                          strstr(u, "generic-challenge-id=") != NULL || strstr(u, "challenge-type=") != NULL);

    if (!rbx_wv_query_param(u, "generic-challenge-id", info->challenge_id, sizeof(info->challenge_id)))
        rbx_wv_query_param(u, "challenge-id", info->challenge_id, sizeof(info->challenge_id));

    if (!rbx_wv_query_param(u, "generic-challenge-type", info->challenge_type, sizeof(info->challenge_type)))
        rbx_wv_query_param(u, "challenge-type", info->challenge_type, sizeof(info->challenge_type));

    if (rbx_wv_query_param(u, "challenge-metadata-json", info->metadata_json, sizeof(info->metadata_json))) {
        sanitize_metadata_json(info->metadata_json, sizeof(info->metadata_json));
    } else {
        snprintf(info->metadata_json, sizeof(info->metadata_json), "{}");
    }
}

int rbx_wv_parse_open_window(const char *json, rbx_wv_challenge_info *info) {
    if (!info) return 0;
    memset(info, 0, sizeof(*info));
    snprintf(info->metadata_json, sizeof(info->metadata_json), "{}");
    if (!json) return 0;
    if (!rbx_wv_json_get_str(json, "url", info->url, sizeof(info->url)) || !info->url[0]) return 0;
    rbx_wv_json_get_str(json, "title", info->title, sizeof(info->title));
    populate_challenge_fields(info);
    return 1;
}

int rbx_wv_parse_direct_url(const char *title, const char *url, rbx_wv_challenge_info *info) {
    if (!info) return 0;
    memset(info, 0, sizeof(*info));
    snprintf(info->metadata_json, sizeof(info->metadata_json), "{}");
    if (!url || !url[0]) return 0;
    snprintf(info->url, sizeof(info->url), "%s", url);
    if (title && title[0]) snprintf(info->title, sizeof(info->title), "%s", title);
    populate_challenge_fields(info);
    return 1;
}

static size_t json_escape_str(const char *src, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p; p++) {
        const char *esc = NULL;
        char ubuf[7];
        switch (*p) {
        case '"': esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\b': esc = "\\b"; break;
        case '\f': esc = "\\f"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        default:
            if (*p < 0x20) {
                snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned)*p);
                esc = ubuf;
            }
            break;
        }
        if (esc) {
            size_t el = strlen(esc);
            if (n + el >= out_sz) break;
            memcpy(out + n, esc, el);
            n += el;
        } else {
            if (n + 1 >= out_sz) break;
            out[n++] = (char)*p;
        }
    }
    out[n] = '\0';
    return n;
}

size_t rbx_wv_build_parsed_json(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    int r = snprintf(out, out_sz,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeParsed\",\"data\":{\"parsed\":true}}}}");
    return r > 0 ? ((size_t)r < out_sz ? (size_t)r : out_sz - 1) : 0;
}

size_t rbx_wv_build_initialized_json(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    int r = snprintf(out, out_sz,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeInitialized\",\"data\":{\"initialized\":true}}}}");
    return r > 0 ? ((size_t)r < out_sz ? (size_t)r : out_sz - 1) : 0;
}

size_t rbx_wv_build_displayed_json(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    int r = snprintf(out, out_sz,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeDisplayed\",\"data\":{\"displayed\":true}}}}");
    return r > 0 ? ((size_t)r < out_sz ? (size_t)r : out_sz - 1) : 0;
}

size_t rbx_wv_build_completed_json(const rbx_wv_challenge_info *info, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    if (info && info->challenge_id[0] && info->challenge_type[0]) {
        char id_esc[520], type_esc[260], meta[2048];
        json_escape_str(info->challenge_id, id_esc, sizeof(id_esc));
        json_escape_str(info->challenge_type, type_esc, sizeof(type_esc));
        snprintf(meta, sizeof(meta), "%s", info->metadata_json[0] ? info->metadata_json : "{}");
        sanitize_metadata_json(meta, sizeof(meta));
        int r = snprintf(out, out_sz,
            "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
            "\"params\":{\"params\":{\"feature\":\"challengeCompleted\","
            "\"data\":{\"challengeId\":\"%s\",\"challengeType\":\"%s\",\"metadata\":%s}}}}",
            id_esc, type_esc, meta);
        return r > 0 ? ((size_t)r < out_sz ? (size_t)r : out_sz - 1) : 0;
    }
    int r = snprintf(out, out_sz,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeCompleted\",\"data\":{}}}}");
    return r > 0 ? ((size_t)r < out_sz ? (size_t)r : out_sz - 1) : 0;
}

size_t rbx_wv_build_abandoned_json(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return 0;
    int r = snprintf(out, out_sz,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeInvalidated\",\"data\":{\"abandoned\":true}}}}");
    return r > 0 ? ((size_t)r < out_sz ? (size_t)r : out_sz - 1) : 0;
}
