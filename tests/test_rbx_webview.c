#include "rbx_webview.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    char out[2048];

    // 1. rbx_wv_json_get_str: slashes, unicode escapes, nested quoted keys, truncation
    const char *json =
        "{\"title\":\"Say \\\"url\\\":\\\"https:\\/\\/evil.com\\\"\","
        "\"isVisible\":true,"
        "\"url\":\"https:\\/\\/www.roblox.com\\/challenge\\/cdn\\/hybrid?app-type=android\\u0026challenge-type=generic\\u0026generic-challenge-id=us-central-123\\u0026generic-challenge-type=captcha\\u0026challenge-metadata-json=%7B%22unifiedCaptchaId%22%3A%22abc%22%7D\"}";
    assert(rbx_wv_json_get_str(json, "title", out, sizeof(out)) == 1);
    assert(strcmp(out, "Say \"url\":\"https://evil.com\"") == 0);
    assert(rbx_wv_json_get_str(json, "isVisible", out, sizeof(out)) == 0);
    assert(rbx_wv_json_get_str(json, "missing", out, sizeof(out)) == 0);

    // 2. rbx_wv_query_param: exact boundary match (must not confuse challenge-id with generic-challenge-id)
    const char *sample_url =
        "https://www.roblox.com/challenge/cdn/hybrid?app-type=android&challenge-type=generic&dark-mode=true"
        "&generic-challenge-id=us-central-123&generic-challenge-type=captcha"
        "&challenge-metadata-json=%7B%22unifiedCaptchaId%22%3A%22abc%22%7D#frag=ignored";
    assert(rbx_wv_query_param(sample_url, "challenge-id", out, sizeof(out)) == 0);
    assert(rbx_wv_query_param(sample_url, "generic-challenge-id", out, sizeof(out)) == 1);
    assert(strcmp(out, "us-central-123") == 0);
    assert(rbx_wv_query_param(sample_url, "generic-challenge-type", out, sizeof(out)) == 1);
    assert(strcmp(out, "captcha") == 0);
    assert(rbx_wv_query_param(sample_url, "challenge-metadata-json", out, sizeof(out)) == 1);
    assert(strcmp(out, "{\"unifiedCaptchaId\":\"abc\"}") == 0);
    assert(rbx_wv_query_param(sample_url, "frag", out, sizeof(out)) == 0);

    // 3. rbx_wv_is_allowed_url
    assert(rbx_wv_is_allowed_url("https://www.roblox.com/challenge/cdn/hybrid?x=1") == 1);
    assert(rbx_wv_is_allowed_url("https://roblox.com/login") == 1);
    assert(rbx_wv_is_allowed_url("https://apis.roblox.com/challenge/v1/continue") == 1);
    assert(rbx_wv_is_allowed_url("http://www.roblox.com/challenge/cdn/hybrid") == 0);
    assert(rbx_wv_is_allowed_url("https://evilroblox.com/challenge") == 0);
    assert(rbx_wv_is_allowed_url("https://roblox.com.evil.com/challenge") == 0);
    assert(rbx_wv_is_allowed_url("https://user@roblox.com/challenge") == 0);
    assert(rbx_wv_is_allowed_url("javascript:alert(1)") == 0);
    assert(rbx_wv_is_allowed_url("https://") == 0);
    assert(rbx_wv_is_allowed_url(NULL) == 0);

    // 4. rbx_wv_parse_open_window + builders
    rbx_wv_challenge_info info;
    assert(rbx_wv_parse_open_window(json, &info) == 1);
    assert(info.is_challenge == 1);
    assert(strcmp(info.challenge_id, "us-central-123") == 0);
    assert(strcmp(info.challenge_type, "captcha") == 0);
    assert(strcmp(info.metadata_json, "{\"unifiedCaptchaId\":\"abc\"}") == 0);
    assert(rbx_wv_is_allowed_url(info.url) == 1);

    char jbuf[4096];
    assert(rbx_wv_build_parsed_json(jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeParsed\",\"data\":{\"parsed\":true}}}}") == 0);

    assert(rbx_wv_build_initialized_json(jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeInitialized\",\"data\":{\"initialized\":true}}}}") == 0);

    assert(rbx_wv_build_displayed_json(jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeDisplayed\",\"data\":{\"displayed\":true}}}}") == 0);

    assert(rbx_wv_build_completed_json(&info, jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeCompleted\","
        "\"data\":{\"challengeId\":\"us-central-123\",\"challengeType\":\"captcha\","
        "\"metadata\":{\"unifiedCaptchaId\":\"abc\"}}}}}") == 0);

    // Base64-encoded challenge-metadata-json (real live Roblox format)
    rbx_wv_challenge_info b64_info;
    assert(rbx_wv_parse_direct_url("Challenge",
        "https://www.roblox.com/challenge/cdn/hybrid?generic-challenge-type=captchav2&app-type=android"
        "&generic-challenge-id=us-central-456"
        "&challenge-metadata-json=eyJjaGFsbGVuZ2VJZCI6ImFiYyIsImFjdGlvblR5cGUiOiJBQ1RJT05fVFlQRV9HQU1FX0pPSU4ifQ%3D%3D"
        "&challenge-type=generic",
        &b64_info) == 1);
    assert(b64_info.is_challenge == 1);
    assert(strcmp(b64_info.metadata_json, "{\"challengeId\":\"abc\",\"actionType\":\"ACTION_TYPE_GAME_JOIN\"}") == 0);
    assert(rbx_wv_build_completed_json(&b64_info, jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeCompleted\","
        "\"data\":{\"challengeId\":\"us-central-456\",\"challengeType\":\"captchav2\","
        "\"metadata\":{\"challengeId\":\"abc\",\"actionType\":\"ACTION_TYPE_GAME_JOIN\"}}}}}") == 0);

    // URL-safe Base64 without padding also decodes cleanly
    rbx_wv_challenge_info b64_nopad;
    assert(rbx_wv_parse_direct_url("Challenge",
        "https://www.roblox.com/challenge/cdn/hybrid?generic-challenge-id=c1&generic-challenge-type=captchav2"
        "&challenge-metadata-json=eyJhIjoiYiJ9",
        &b64_nopad) == 1);
    assert(strcmp(b64_nopad.metadata_json, "{\"a\":\"b\"}") == 0);

    // Corrupt metadata / invalid Base64 fallback to {} + escaping of quotes in challenge_id
    rbx_wv_challenge_info tricky;
    assert(rbx_wv_parse_direct_url("Security",
        "https://www.roblox.com/challenge/cdn/hybrid?generic-challenge-id=id%221&generic-challenge-type=rostile&challenge-metadata-json=notjson%7B%7D",
        &tricky) == 1);
    assert(tricky.is_challenge == 1);
    assert(strcmp(tricky.metadata_json, "{}") == 0);
    assert(rbx_wv_build_completed_json(&tricky, jbuf, sizeof(jbuf)) > 0);
    assert(strstr(jbuf, "\"challengeId\":\"id\\\"1\"") != NULL);
    assert(strstr(jbuf, "\"metadata\":{}") != NULL);

    // Fallback non-generic challenge completed payload
    rbx_wv_challenge_info legacy;
    assert(rbx_wv_parse_direct_url("Captcha", "https://www.roblox.com/captcha/app/login?hybrid-return-token=1", &legacy) == 1);
    assert(legacy.is_challenge == 1);
    assert(rbx_wv_build_completed_json(&legacy, jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeCompleted\",\"data\":{}}}}") == 0);

    assert(rbx_wv_build_abandoned_json(jbuf, sizeof(jbuf)) > 0);
    assert(strcmp(jbuf,
        "{\"moduleID\":\"Navigation\",\"functionName\":\"navigateToFeature\","
        "\"params\":{\"params\":{\"feature\":\"challengeInvalidated\",\"data\":{\"abandoned\":true}}}}") == 0);

    // Non-challenge Roblox URL
    rbx_wv_challenge_info info_url;
    assert(rbx_wv_parse_direct_url("Help", "https://www.roblox.com/info/terms", &info_url) == 1);
    assert(info_url.is_challenge == 0);

    printf("test_rbx_webview: all checks passed\n");
    return 0;
}
