// web_check.h — a sign-in's human check (a Geetest puzzle) shown to the user in the console's browser
#pragma once
#include <stddef.h>

// What a game's SDK got from its server to show Geetest's puzzle (version 3: gt + challenge;
// version 4: gt is the captcha id, risk_type its kind, user_info what the SDK passes as its
// userInfo). The values go into the page as they are: letters, digits, - _ . only (else refused),
// except user_info, a JSON text that is escaped.
typedef struct {
    int v4;
    const char *gt, *challenge, *risk_type, *user_info;
    int new_captcha, success;
    const char *api_server_v3;   // Geetest 3's server ("api-na.geetest.com" when NULL)
    const char *who;             // what asks, for the page's title ("HoYoverse")
} geetest_ask;

// The puzzle on a page this engine serves (port 9026, a fresh path each time); the console's
// browser opens on it, and the notification says its address for a phone or PC on the same
// network. Waits up to 10 minutes. *answer: Geetest's answer as it gives it (a JSON object:
// geetest_challenge / geetest_validate / geetest_seccode, or lot_number / captcha_output /
// pass_token / gen_time / captcha_id). 1; -1 when Geetest refused the puzzle on the page (its
// ask expired: the caller asks its server for a new one); 0 with why.
int droid_geetest(const geetest_ask *q, char *answer, size_t room, char *why, size_t wroom);

// The QR code (its size x size modules, 1 = dark) of the puzzle's short address while one waits,
// else NULL: for the overlay to draw
const unsigned char *droid_check_qr(int *size);
unsigned droid_check_qr_ver(void);

// A page of ours was open in a browser in the last seconds (it asks the console what comes next)
int droid_page_active(int seconds);
// A text (an e-mail code) asked on that page: a box comes up there. 1 with *out; 0 no answer in
// seconds; -1 no page open (or it was closed): ask another way (the console's keyboard).
int droid_page_ask(const char *prompt, char *out, size_t room, int seconds);

// A sign-in code from a phone: the page (the QR code of its short address on the game's screen)
// links to the sign-in site (link: https only) and has a box to paste what that site shows,
// posted back here. Waits up to seconds. 1 with *out (what was pasted, as it was); 0 none.
int droid_web_code(const char *who, const char *link, const char *link_text, const char *prompt, char *out, size_t room,
                   int seconds);

// Serve a short http://<ps5>:9026/ redirect + QR code for an external HTTPS URL (e.g. Roblox challenge).
int droid_web_redirect_set(const char *target_url, char *short_url, size_t room);
void droid_web_redirect_clear(void);
