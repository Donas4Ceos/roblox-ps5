#ifndef RBX_WEBVIEW_H
#define RBX_WEBVIEW_H

#include <stddef.h>

typedef struct {
    char url[4096];
    char title[256];
    char challenge_id[256];
    char challenge_type[128];
    char metadata_json[2048];
    int is_challenge;
} rbx_wv_challenge_info;

// Extract a JSON string value by key into out (handling escapes and \u00XX). Returns 1 if found.
int rbx_wv_json_get_str(const char *json, const char *key, char *out, size_t out_sz);

// Extract and percent-decode a query parameter from a URL. Returns 1 if found.
int rbx_wv_query_param(const char *url, const char *param, char *out, size_t out_sz);

// Returns 1 iff url is a clean https:// URL for roblox.com or *.roblox.com.
int rbx_wv_is_allowed_url(const char *url);

// Parse MessageBus WebView.openWindow request JSON into info. Returns 1 if URL extracted.
int rbx_wv_parse_open_window(const char *json, rbx_wv_challenge_info *info);

// Populate info directly from a title + URL (e.g. openNativeOverlay). Returns 1 if URL non-empty.
int rbx_wv_parse_direct_url(const char *title, const char *url, rbx_wv_challenge_info *info);

// Format Hybrid JS callback JSON payloads for WebViewProtocol_signalJavascriptCallback.
size_t rbx_wv_build_parsed_json(char *out, size_t out_sz);
size_t rbx_wv_build_initialized_json(char *out, size_t out_sz);
size_t rbx_wv_build_displayed_json(char *out, size_t out_sz);
size_t rbx_wv_build_completed_json(const rbx_wv_challenge_info *info, char *out, size_t out_sz);
size_t rbx_wv_build_abandoned_json(char *out, size_t out_sz);

#endif
