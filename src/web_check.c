// web_check.c — a sign-in's human check, a Geetest puzzle, for any game's SDK.
//
// Android SDKs show Geetest's puzzle in its own Android view (HoYoverse's GeeTestUtils
// .startGeeTest3 / 4, Geetest's GT3GeetestUtils / GTCaptcha4Client). There are no Android views
// here, but Geetest's web version is the same puzzle with the same answer, and unlike reCAPTCHA
// or hCaptcha it isn't tied to a web site's name: a page served from this console works. So the
// page is served here (port 9026), the console's own browser opens on it (a phone or PC on the
// same network can open it too), and the answer the page posts back is handed to the SDK's code,
// which sends it on as its SDK would. The person solves the puzzle: nothing is solved for them.
// Nothing typed goes through the page; it is only Geetest's puzzle.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>

#include "android_shim.h"
#include "qr.h"
#include "web_check.h"

int sceSystemServiceLaunchWebBrowser(const char *uri, void *param);
int droid_import_missing(const char *name); // app_main.c

#define CHECK_PORT 9026
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static char page_path[24]; // "/c/<8 hex>": the page (and "/done" after it, its answer); "" when none
static char page[32768];
static char result[2048];
static int ready, expired, seen_ready, page_fetched, server_up;
static char expired_why[240]; // what the page said Geetest answered
// a text the game asks for on the page (droid_page_ask): its prompt, the answer
static char ask_prompt[200], ask_answer[64];
static int ask_on, ask_ready;
static int code_mode; // the page is droid_web_code's (a sign-in code pasted), not a puzzle
static volatile long last_poll; // when a page last asked /state (monotonic seconds)
static long mono_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}

// The QR code of the short address (http://<console>:9026/, which goes to the puzzle) while one
// waits: drawn on the game's screen by the overlay (gl_overlay.inc), to scan with a phone
static uint8_t qr_mod[QR_MAX_SIZE * QR_MAX_SIZE];
static int qr_n;
static volatile int qr_on;
static volatile unsigned qr_ver;
static char redirect_url[4096];
const uint8_t *droid_check_qr(int *n) {
    if (!qr_on) return NULL;
    *n = qr_n;
    return qr_mod;
}
unsigned droid_check_qr_ver(void) { return qr_ver; }

// the pages' shared script: say(), and follow(): poll the console for what comes next
#define FOLLOW_JS                                                                                                    \
    "function say(t){document.getElementById(\"s\").innerHTML=t;}\n"                                              \
    "function esc(t){return String(t).replace(/&/g,\"&amp;\").replace(/</g,\"&lt;\").replace(/>/g,\"&gt;\");}\n"   \
    "function follow(m){say(m);var idle=0,t=setInterval(function(){var x=new XMLHttpRequest();x.open(\"GET\",\"/state\",true);" \
    "x.onload=function(){var s;try{s=JSON.parse(x.responseText);}catch(e){return;}"                                \
    "if(s.puzzle&&s.puzzle!=location.pathname){clearInterval(t);location.href=s.puzzle;return;}"                     \
    "if(s.ask){clearInterval(t);ask(s.ask);return;}"                                                                \
    "if(++idle==60)say(\"Nothing more asked here: back to the game (PS button, then the game).\");};"            \
    "x.onerror=function(){if(++idle>=30){clearInterval(t);say(\"The game isn't answering: is it still open?\");}};x.send();},2000);}\n" \
    "function ask(p){say(esc(p)+\"<br><input id=\\\"a\\\" maxlength=\\\"32\\\" autocomplete=\\\"one-time-code\\\" \"+" \
    "\"style=\\\"font:30px monospace;width:8em;margin:18px;text-align:center\\\"><br>\"+"                          \
    "\"<button id=\\\"b\\\" style=\\\"font:24px sans-serif;padding:8px 28px\\\">Send</button>\");"                 \
    "var i=document.getElementById(\"a\"),b=document.getElementById(\"b\"),sent=0;i.focus();"                     \
    "var hb=setInterval(function(){var y=new XMLHttpRequest();y.open(\"GET\",\"/state\",true);y.onload=function(){" \
    "var s;try{s=JSON.parse(y.responseText);}catch(e){return;}if(!s.ask&&!sent){clearInterval(hb);"                 \
    "follow(\"The game isn't asking here any more: look at the game.\");}};y.send();},3000);"                      \
    "var go=function(){var v=i.value.replace(/\\s/g,\"\");if(!v)return;sent=1;clearInterval(hb);b.disabled=true;"  \
    "var x=new XMLHttpRequest();"                                                                                   \
    "x.open(\"POST\",\"/answer\",true);x.setRequestHeader(\"Content-Type\",\"text/plain\");"                         \
    "x.onload=function(){follow(x.status==200?\"Sent. Waiting for the game...\":\"Not taken (\"+x.status+\"): waiting for the game...\");};" \
    "x.send(v);};b.onclick=go;i.onkeydown=function(e){if(e.keyCode==13)go();};}\n"

// the page with no puzzle (the short address, between steps): it follows the console too
static const char idle_page[] =
    "<!doctype html><html><head><meta name=\"referrer\" content=\"never\"><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>Sign-in check</title>"
    "<style>body{background:#14161e;color:#eee;font:22px sans-serif;text-align:center;margin:0;padding:60px 20px}a{color:#8cf}</style>"
    "</head><body><h2>Sign-in check</h2><p id=\"s\"></p><script>\n" FOLLOW_JS
    "follow(\"Waiting for what the game asks next...\");\n</script></body></html>";

// the page: Geetest's own loader, its puzzle in "bind" mode (shown at once), the answer posted back
static const char page_fmt[] =
    // (no referrer: the app's own page is a file:// one, which sends none, and genshin.py's page
    // says so too; with this console's address as the referrer Geetest answered "illegal
    // risk_type" at once, every time, 2026-11-28)
    "<!doctype html><html><head><meta name=\"referrer\" content=\"never\"><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>%s check</title><style>body{background:#14161e;color:#eee;font:22px sans-serif;text-align:center;"
    "margin:0;padding:60px 20px}a{color:#8cf}</style></head><body><h2>%s sign-in check</h2>"
    "<p id=\"s\">Loading the puzzle...</p>%s<script>\n"
    "var C={v4:%d,gt:\"%s\",challenge:\"%s\",newc:%s,ok:%s,risk:\"%s\",info:\"%s\",api3:\"%s\"};\n"
    FOLLOW_JS
    "var again=\" <a href=\\\"/\\\">Again</a>\";\n"
    "function ping(w,b,f){var x=new XMLHttpRequest();x.open(\"POST\",location.pathname+\"/\"+w,true);"
    "x.setRequestHeader(\"Content-Type\",\"text/plain\");x.onload=function(){if(f)f(x.responseText);};try{x.send(b||\"\");}catch(z){}}\n"
    "var kinds=[\"h5\",\"web\",\"android\"],kind=0;\n"
    "var failed=0;function fail(e){var m=e&&(e.msg||e.code)?(e.code||\"\")+\" \"+(e.msg||\"\"):JSON.stringify(e);"
    "ping(\"try\",(kinds[kind]||\"web\")+\" \"+String(m).substring(0,160));"
    "if(C.v4&&kind+1<kinds.length&&!failed){kind++;say(\"Asking Geetest once more...\");setTimeout(start,1100);return;}"
    "if(failed++)return;"
    "say(\"Geetest refused this puzzle (\"+m+\").\");"
    "ping(\"expired\",String(m).substring(0,200),function(t){if(t==\"elsewhere\")say(\"This puzzle is already open on another screen "
    "(the console's browser or a phone): solve it there.\");else follow(\"Geetest refused this puzzle (\"+esc(m)+\"). "
    "Waiting for what the game does next...\");});}\n"
    "function send(v){var x=new XMLHttpRequest();x.open(\"POST\",location.pathname+\"/done\",true);"
    "x.setRequestHeader(\"Content-Type\",\"text/plain\");"
    "x.onload=function(){if(x.status==200)follow(\"Done: the game goes on. Stay here: if it asks for more (another puzzle, "
    "the e-mail code), it comes up on this page.\");else say(\"The game didn't take it (\"+x.status+\").\"+again);};"
    "x.onerror=function(){say(\"The game didn't answer: is it still open?\"+again);};x.send(JSON.stringify(v));}\n"
    "function hooks(c,show){c.onReady(function(){say(\"Solve the puzzle.\");ping(\"ready\",kinds[kind]||\"web\");show(c);});"
    "c.onSuccess(function(){var v=c.getValidate();if(C.v4&&v&&!v.captcha_id)v.captcha_id=C.gt;say(\"Sending...\");send(v);});"
    "c.onError(fail);"
    "if(c.onClose)c.onClose(function(){say(\"Closed.\"+again);});}\n"
    "function start(){if(C.v4){if(!window.initGeetest4){say(\"Geetest didn't load (internet?)\"+again);return;}"
    "var o={captchaId:C.gt,product:\"bind\",language:\"eng\",hideSuccess:true,"
    "apiServers:[\"gcaptcha4.captchami.com\",\"gcaptcha4.geetest.com\"],staticServers:[\"static.captchami.com\",\"static.geetest.com\"]};"
    "if(C.risk)o.riskType=C.risk;if(C.info)o.userInfo=C.info;if(kinds[kind])o.clientType=kinds[kind];o.onError=fail;"
    "initGeetest4(o,function(c){hooks(c,function(c){c.showCaptcha();});});}"
    "else{if(!window.initGeetest){say(\"Geetest didn't load (internet?)\"+again);return;}"
    "initGeetest({gt:C.gt,challenge:C.challenge,new_captcha:C.newc,offline:!C.ok,product:\"bind\",lang:\"en\",https:true,"
    "api_server:C.api3},function(c){hooks(c,function(c){c.verify();});});}}\n"
    "</script><script src=\"%s\" referrerpolicy=\"no-referrer\" onload=\"start()\" onerror=\"say('Geetest could not load: no internet?')\"></script>"
    "</body></html>";

// letters, digits, - _ . only (what goes into the page as it is)
static int plain(const char *t) {
    for (; t && *t; t++)
        if (!isalnum((unsigned char)*t) && *t != '-' && *t != '_' && *t != '.') return 0;
    return 1;
}
// a text inside a JS "..." string in a page: quotes, backslashes, < > & and control characters
// as \uXXXX
static void js_esc(const char *in, char *out, size_t room) {
    size_t k = 0;
    for (; in && *in && k + 7 < room; in++) {
        const unsigned char c = (unsigned char)*in;
        if (c < 0x20 || c == '"' || c == '\\' || c == '<' || c == '>' || c == '&' || c == '\'' || c >= 0x7f)
            k += (size_t)snprintf(out + k, room - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
}

static void send_all(int c, const char *p, size_t n) {
    while (n) {
        const ssize_t r = send(c, p, n, 0);
        if (r <= 0) return;
        p += r, n -= (size_t)r;
    }
}
static void reply(int c, const char *status, const char *type, const char *body) {
    char head[320];
    const int n = snprintf(head, sizeof(head),
                           "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\n"
                           "Referrer-Policy: no-referrer\r\nConnection: close\r\n\r\n",
                           status, type, (unsigned)strlen(body));
    send_all(c, head, (size_t)n);
    send_all(c, body, strlen(body));
}
// a header line's number in a request head (any case); 0 when it isn't there
static size_t head_number(const char *head, const char *name) {
    const size_t nl = strlen(name);
    for (const char *p = head; (p = strstr(p, "\r\n"));) {
        p += 2;
        if (!strncasecmp(p, name, nl) && p[nl] == ':') return (size_t)strtoul(p + nl + 1, NULL, 10);
    }
    return 0;
}
// a puzzle's answer as Geetest gives it: one JSON object, plain printable text, its own fields
static int answer_ok(const char *b, size_t n) {
    if (n < 10 || n >= sizeof(result) || b[0] != '{' || b[n - 1] != '}') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)b[i] < 0x20 || (unsigned char)b[i] > 0x7e) return 0;
    return strstr(b, "geetest_validate") || strstr(b, "lot_number");
}
// a pasted sign-in code (the code, or the page it came on): printable text
static int code_ok(const char *b, size_t n) {
    if (n < 4 || n >= sizeof(result)) return 0;
    for (size_t i = 0; i < n; i++)
        if (((unsigned char)b[i] < 0x20 && b[i] != '\n' && b[i] != '\r' && b[i] != '\t') || (unsigned char)b[i] > 0x7e) return 0;
    return 1;
}
static void *server(void *arg) {
    const int s = (int)(intptr_t)arg;
    static char req[8192];
    for (;;) {
        const int c = accept(s, NULL, NULL);
        if (c < 0) {
            usleep(200 * 1000);
            continue;
        }
        struct timeval tv = { 5, 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        size_t got = 0;
        ssize_t r;
        char *end = NULL;
        while (got + 1 < sizeof(req) && (r = recv(c, req + got, sizeof(req) - 1 - got, 0)) > 0) {
            got += (size_t)r;
            req[got] = 0;
            if (!end) end = strstr(req, "\r\n\r\n");
            if (end && got - (size_t)(end + 4 - req) >= head_number(req, "Content-Length")) break;
        }
        req[got] = 0;
        char method[8] = "", path[96] = "", done[40];
        sscanf(req, "%7s %95s", method, path);
        pthread_mutex_lock(&lock);
        snprintf(done, sizeof(done), "%s/done", page_path);
        char gone[40], shown[40];
        snprintf(gone, sizeof(gone), "%s/expired", page_path);
        snprintf(shown, sizeof(shown), "%s/ready", page_path);
        if (!strcmp(method, "GET") && !strcmp(path, "/state")) { // what a page should show now
            last_poll = mono_s();
            static char st[600], pe[300];
            js_esc(ask_on && !ask_ready ? ask_prompt : "", pe, sizeof(pe));
            snprintf(st, sizeof(st), "{\"puzzle\":\"%s\",\"ask\":\"%s\"}", page_path, pe);
            reply(c, "200 OK", "application/json", st);
        } else if (!strcmp(method, "POST") && !strcmp(path, "/answer") && end) {
            const char *b = end + 4;
            size_t n = strlen(b), k = 0;
            int ok = ask_on && !ask_ready && n > 0 && n < sizeof(ask_answer);
            for (size_t i = 0; ok && i < n; i++)
                if ((unsigned char)b[i] <= 0x20 || (unsigned char)b[i] >= 0x7f) ok = 0;
            if (ok) {
                for (k = 0; k < n; k++) ask_answer[k] = b[k];
                ask_answer[k] = 0;
                ask_ready = 1;
                pthread_cond_broadcast(&cond);
                reply(c, "200 OK", "text/plain", "ok");
            } else reply(c, "409 Conflict", "text/plain", "nothing asked now");
        } else if (!strcmp(method, "GET") && !strcmp(path, "/url")) {
            if (redirect_url[0]) reply(c, "200 OK", "text/plain; charset=utf-8", redirect_url);
            else reply(c, "404 Not Found", "text/plain", "no redirect url active");
        } else if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/r"))) { // the short address: to the puzzle or challenge
            if (page_path[0]) {
                char head[260];
                const int n = snprintf(head, sizeof(head),
                                       "HTTP/1.0 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\nCache-Control: no-store\r\n"
                                       "Referrer-Policy: no-referrer\r\nConnection: close\r\n\r\n",
                                       page_path);
                send_all(c, head, (size_t)n);
            } else if (redirect_url[0]) {
                static char rhead[4400];
                droid_log("web check: phone/PC opened challenge redirect (/url has raw link)");
                const int n = snprintf(rhead, sizeof(rhead),
                                       "HTTP/1.0 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\nCache-Control: no-store\r\n"
                                       "Referrer-Policy: no-referrer\r\nConnection: close\r\n\r\n",
                                       redirect_url);
                send_all(c, rhead, (size_t)n);
            } else {
                reply(c, "200 OK", "text/html; charset=utf-8", idle_page);
            }
        } else if (page_path[0] && !strcmp(method, "POST") && !strcmp(path, gone) && end) {
            const char *body = end + 4;
            size_t n = strlen(body), k = 0;
            for (size_t i = 0; i < n && k + 1 < sizeof(expired_why); i++)
                if ((unsigned char)body[i] >= 0x20 && (unsigned char)body[i] < 0x7f) expired_why[k++] = body[i];
            expired_why[k] = 0;
            if (seen_ready) { // (the puzzle is on another screen already: that one goes on)
                droid_log("web check: a second screen's copy of the puzzle was refused (%s): the first one goes on", expired_why);
                reply(c, "200 OK", "text/plain", "elsewhere");
            } else {
                if (!ready) {
                    expired = 1;
                    pthread_cond_broadcast(&cond);
                }
                reply(c, "200 OK", "text/plain", "ok");
            }
        } else if (page_path[0] && !strcmp(method, "POST") && end && strlen(path) == strlen(page_path) + 4 &&
                   !strncmp(path, page_path, strlen(page_path)) && !strcmp(path + strlen(page_path), "/try")) {
            char said[200];
            size_t k = 0;
            for (const char *b = end + 4; *b && k + 1 < sizeof(said); b++)
                if ((unsigned char)*b >= 0x20 && (unsigned char)*b < 0x7f) said[k++] = *b;
            said[k] = 0;
            droid_log("web check: Geetest refused a try (asked as %s)", said);
            reply(c, "200 OK", "text/plain", "ok");
        } else if (page_path[0] && !strcmp(method, "POST") && !strcmp(path, shown)) {
            if (!seen_ready++) // (its body: how the page asked Geetest, "web" or "android")
                droid_log("web check: the puzzle is on screen (Geetest gave it, asked as %.12s)", end && strlen(end + 4) ? end + 4 : "?");
            reply(c, "200 OK", "text/plain", "ok");
        } else if (page_path[0] && !strcmp(method, "GET") && !strcmp(path, page_path)) {
            last_poll = mono_s();
            page_fetched = 1;
            reply(c, "200 OK", "text/html; charset=utf-8", page);
        } else if (page_path[0] && !strcmp(method, "POST") && !strcmp(path, done) && end) {
            const char *body = end + 4;
            const size_t n = strlen(body);
            if (!ready && (code_mode ? code_ok(body, n) : answer_ok(body, n))) {
                memcpy(result, body, n + 1);
                ready = 1;
                pthread_cond_broadcast(&cond);
                reply(c, "200 OK", "text/plain", "ok");
            } else reply(c, "400 Bad Request", "text/plain", "not a puzzle's answer");
        } else {
            reply(c, "404 Not Found", "text/plain", "nothing here");
        }
        pthread_mutex_unlock(&lock);
        close(c);
    }
    return NULL;
}
static int server_start(void) {
    if (server_up) return 1;
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    if (s >= 0) setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(CHECK_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
        droid_log("web check: port %d not open (errno %d)", CHECK_PORT, errno);
        if (s >= 0) close(s);
        return 0;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, server, (void *)(intptr_t)s) != 0) {
        close(s);
        return 0;
    }
    pthread_detach(t);
    server_up = 1;
    return 1;
}
// this console's address on its network (what a phone would open), or "" (no packet is sent)
static void lan_address(char *out, size_t room) {
    out[0] = 0;
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a, me;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    a.sin_addr.s_addr = inet_addr("8.8.8.8");
    socklen_t len = sizeof(me);
    if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0 && getsockname(s, (struct sockaddr *)&me, &len) == 0)
        inet_ntop(AF_INET, &me.sin_addr, out, (socklen_t)room);
    if (s >= 0) close(s);
}
// a page path nobody guesses: /dev/urandom, else the clock
static void fresh_path(char *out, size_t room) {
    unsigned char r[4] = { 0 };
    const int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, r, sizeof(r)) != (ssize_t)sizeof(r)) {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        const uint32_t v = (uint32_t)t.tv_nsec * 2654435761u ^ (uint32_t)t.tv_sec ^ (uint32_t)(uintptr_t)out;
        memcpy(r, &v, sizeof(r));
    }
    if (fd >= 0) close(fd);
    snprintf(out, room, "/c/%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
}

int droid_geetest(const geetest_ask *q, char *answer, size_t room, char *why, size_t wroom) {
    const char *who = q->who && q->who[0] ? q->who : "Sign-in";
    const char *api3 = q->api_server_v3 && q->api_server_v3[0] ? q->api_server_v3 : "api-na.geetest.com";
    // (the values the SDK got are escaped into the page, whatever they hold: HoYoverse's
    // Geetest 4 ask was once refused here for a character a stricter check didn't take,
    // 2026-11-28; the puzzle never opened)
    droid_log("web check: Geetest %d asked: gt %u characters%s, challenge %u, risk type (%u characters) \"%.200s\"", q->v4 ? 4 : 3,
              (unsigned)(q->gt ? strlen(q->gt) : 0), q->gt && !plain(q->gt) ? " (not only letters / digits)" : "",
              (unsigned)(q->challenge ? strlen(q->challenge) : 0), (unsigned)(q->risk_type ? strlen(q->risk_type) : 0),
              q->risk_type ? q->risk_type : "");
    if (!q->gt || !q->gt[0] || (!q->v4 && (!q->challenge || !q->challenge[0])) || !plain(api3) || !plain(who)) {
        snprintf(why, wroom, "the puzzle %s asked for had no %s", who, !q->gt || !q->gt[0] ? "captcha id" : "challenge");
        return 0;
    }
    if (!server_start()) {
        snprintf(why, wroom, "the puzzle's page couldn't be served (port %d busy)", CHECK_PORT);
        return 0;
    }
    // (each whole, escaped: up to 6 characters a character; static: one puzzle at a time)
    static char info[1600], gt[800], challenge[1600], risk[3200];
    js_esc(q->user_info, info, sizeof(info));
    js_esc(q->gt, gt, sizeof(gt));
    js_esc(q->challenge, challenge, sizeof(challenge));
    js_esc(q->risk_type, risk, sizeof(risk));
    char path[24];
    fresh_path(path, sizeof(path));
    char url[96], lan[64], msg[400];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", CHECK_PORT, path);
    lan_address(lan, sizeof(lan));
    // the QR code of the short address: on the game's screen (the overlay) and on the page (for a
    // phone, when the console's browser is in front of the game)
    static char qr_block[16384];
    qr_block[0] = 0;
    int qr_ok = 0;
    if (lan[0]) {
        char short_url[96];
        snprintf(short_url, sizeof(short_url), "http://%s:%d/", lan, CHECK_PORT);
        qr_ok = qr_encode(short_url, qr_mod, &qr_n);
        if (qr_ok) {
            const int w = qr_n + 8;
            size_t k = (size_t)snprintf(qr_block, sizeof(qr_block),
                                        "<p style=\"font-size:18px\">Or on a phone: scan this (or open %s)</p>"
                                        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 %d %d\" width=\"260\" height=\"260\" "
                                        "shape-rendering=\"crispEdges\"><rect width=\"%d\" height=\"%d\" fill=\"#fff\"/><path fill=\"#000\" d=\"",
                                        short_url, w, w, w, w);
            for (int y = 0; y < qr_n && k + 64 < sizeof(qr_block); y++)
                for (int x = 0; x < qr_n;) {
                    if (!qr_mod[y * qr_n + x]) {
                        x++;
                        continue;
                    }
                    int run = 1;
                    while (x + run < qr_n && qr_mod[y * qr_n + x + run]) run++;
                    k += (size_t)snprintf(qr_block + k, sizeof(qr_block) - k, "M%d %dh%dv1h-%dz", x + 4, y + 4, run, run);
                    x += run;
                }
            if (k + 16 < sizeof(qr_block)) snprintf(qr_block + k, sizeof(qr_block) - k, "\"/></svg>");
            else qr_block[0] = 0;
        }
    }
    pthread_mutex_lock(&lock);
    snprintf(page_path, sizeof(page_path), "%s", path);
    snprintf(page, sizeof(page), page_fmt, who, who, qr_block, q->v4 ? 1 : 0, gt, challenge, q->new_captcha ? "true" : "false",
             q->success ? "true" : "false", risk, info, api3,
             q->v4 ? "https://static.geetest.com/v4/gt4.js" : "https://static.geetest.com/static/js/gt.0.4.9.js");
    ready = expired = seen_ready = page_fetched = 0;
    result[0] = expired_why[0] = 0;
    pthread_mutex_unlock(&lock);
    qr_on = qr_ok;
    qr_ver++;
    // Where it is solved: on a phone first (the QR code on the game's screen: the game stays in
    // front, nothing to switch back from), or on a page already open (it follows to this puzzle by
    // itself). The console's browser only when no page has opened the puzzle after 45 s: it puts
    // the game behind it.
    const int following = droid_page_active(20);
    int opened = 0, tried_browser = 0;
    if (following)
        snprintf(msg, sizeof(msg), "%s's check: a new puzzle on the page that's open (phone or browser): solve it there", who);
    else
        snprintf(msg, sizeof(msg), "%s's check: scan the QR code on the game's screen with your phone (or open http://%s:%d). Solve it quickly: it expires.",
                 who, lan[0] ? lan : "<this console>", CHECK_PORT);
    droid_show(msg);

    // up to 10 minutes; the notification again every 20 s (it goes away by itself)
    struct timespec start;
    clock_gettime(CLOCK_REALTIME, &start);
    pthread_mutex_lock(&lock);
    for (int step = 1; !ready && !expired && step <= 120; step++) {
        struct timespec until = start;
        until.tv_sec += 5 * step;
        while (!ready && !expired)
            if (pthread_cond_timedwait(&cond, &lock, &until) == ETIMEDOUT) break;
        if (ready || expired) break;
        const int secs = 5 * step;
        if (!page_fetched && secs >= 45 && !tried_browser) { // (no phone, no page: the console's browser)
            tried_browser = 1;
            pthread_mutex_unlock(&lock);
#ifndef DROID_PC
            if (!droid_import_missing("sceSystemServiceLaunchWebBrowser")) {
                const int rc = sceSystemServiceLaunchWebBrowser(url, NULL);
                droid_log("web check: no page opened the puzzle in 45 s: the console's browser on it (Geetest %d) -> %#x", q->v4 ? 4 : 3,
                          (unsigned)rc);
                opened = rc == 0;
            }
#endif
            droid_show(opened ? "No phone opened the puzzle: it's in the console's browser now (back to the game afterwards: PS button)"
                              : msg);
            pthread_mutex_lock(&lock);
        } else if (secs % 20 == 0 && !page_fetched) {
            pthread_mutex_unlock(&lock);
            droid_show(msg);
            pthread_mutex_lock(&lock);
        }
    }
    const int got = ready && strlen(result) < room, gone = !ready && expired;
    if (got) memcpy(answer, result, strlen(result) + 1);
    page_path[0] = 0; // (the page is gone)
    qr_on = 0;
    qr_ver++;
    pthread_mutex_unlock(&lock);
    if (gone) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        const long waited = (long)(now.tv_sec - start.tv_sec);
        // a refusal at once is not an expiry: asking for another puzzle would only loop (it did,
        // a refusal a second, 2026-11-28); said, and left there
        if (waited < 45) {
            droid_log("web check: Geetest refused the puzzle at once (%s, after %ld s): not asked again", expired_why, waited);
            snprintf(why, wroom, "Geetest refused %s's puzzle (%s)", who, expired_why[0] ? expired_why : "no reason given");
            return 0;
        }
        droid_log("web check: Geetest refused the puzzle after %ld s (%s): expired, a new one is asked for", waited, expired_why);
        snprintf(why, wroom, "%s's puzzle expired", who);
        return -1;
    }
    if (!got) {
        snprintf(why, wroom, "%s's puzzle wasn't solved in 10 minutes", who);
        return 0;
    }
    droid_log("web check: puzzle solved (a %u-byte answer)", (unsigned)strlen(answer));
    droid_show("Puzzle solved: signing in...");
    return 1;
}

// the page for a sign-in code: the sign-in site's link, a box to paste what it shows, sent back
static const char code_page_fmt[] =
    "<!doctype html><html><head><meta name=\"referrer\" content=\"never\"><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>%s sign-in</title>"
    "<style>body{background:#14161e;color:#eee;font:20px sans-serif;text-align:center;margin:0;padding:40px 16px}"
    "a{color:#8cf}.b{display:inline-block;background:#2a6df4;color:#fff;text-decoration:none;padding:14px 26px;border-radius:8px;font-size:22px}"
    "textarea{font:16px monospace;width:92%%;max-width:560px;height:110px;margin:14px 0}"
    "button{font:22px sans-serif;padding:10px 30px}</style></head><body><h2>%s sign-in</h2>"
    "<p>1. Sign in to your %s account here:</p><p><a class=\"b\" href=\"%s\" target=\"_blank\" rel=\"noreferrer\">%s</a></p>"
    "<p>2. %s</p><textarea id=\"a\" autocomplete=\"off\" autocapitalize=\"off\" spellcheck=\"false\" "
    "placeholder=\"paste it here\"></textarea><br><button id=\"b\">Send to the console</button><p id=\"s\"></p><script>\n"
    FOLLOW_JS
    "var i=document.getElementById(\"a\"),b=document.getElementById(\"b\");\n"
    "b.onclick=function(){var v=i.value.trim();if(!v)return;b.disabled=true;say(\"Sending...\");var x=new XMLHttpRequest();"
    "x.open(\"POST\",location.pathname+\"/done\",true);x.setRequestHeader(\"Content-Type\",\"text/plain\");"
    "x.onload=function(){if(x.status==200){i.value=\"\";say(\"Sent: look at the console.\");}"
    "else{b.disabled=false;say(\"The console didn't take it (\"+x.status+\"): is the game still asking?\");}};"
    "x.onerror=function(){b.disabled=false;say(\"The console didn't answer: is the game still open?\");};x.send(v);};\n"
    "</script></body></html>";

int droid_web_code(const char *who, const char *link, const char *link_text, const char *prompt, char *out, size_t room,
                   int seconds) {
    if (!who || !plain(who) || !link || strpbrk(link, "\"<>'\\ ") || strncmp(link, "https://", 8)) return 0;
    if (!server_start()) return 0;
    char path[24], lan[64], msg[400], short_url[96];
    fresh_path(path, sizeof(path));
    lan_address(lan, sizeof(lan));
    if (!lan[0]) return 0;
    snprintf(short_url, sizeof(short_url), "http://%s:%d/", lan, CHECK_PORT);
    int qr_ok = qr_encode(short_url, qr_mod, &qr_n);
    char lt[200], pr[400];
    size_t k = 0; // (the link's text and the prompt: our own words, < > & escaped anyway)
    for (const char *t = link_text ? link_text : "Sign in"; *t && k + 6 < sizeof(lt); t++)
        k += *t == '<' ? (size_t)snprintf(lt + k, sizeof(lt) - k, "&lt;") : *t == '>' ? (size_t)snprintf(lt + k, sizeof(lt) - k, "&gt;")
           : *t == '&' ? (size_t)snprintf(lt + k, sizeof(lt) - k, "&amp;") : (lt[k] = *t, 1);
    lt[k] = 0;
    k = 0;
    for (const char *t = prompt ? prompt : "Paste the code it shows:"; *t && k + 6 < sizeof(pr); t++)
        k += *t == '<' ? (size_t)snprintf(pr + k, sizeof(pr) - k, "&lt;") : *t == '>' ? (size_t)snprintf(pr + k, sizeof(pr) - k, "&gt;")
           : *t == '&' ? (size_t)snprintf(pr + k, sizeof(pr) - k, "&amp;") : (pr[k] = *t, 1);
    pr[k] = 0;
    pthread_mutex_lock(&lock);
    snprintf(page_path, sizeof(page_path), "%s", path);
    snprintf(page, sizeof(page), code_page_fmt, who, who, who, link, lt, pr);
    ready = expired = seen_ready = page_fetched = 0;
    result[0] = expired_why[0] = 0;
    code_mode = 1;
    pthread_mutex_unlock(&lock);
    qr_on = qr_ok;
    qr_ver++;
    snprintf(msg, sizeof(msg), "%s sign-in: scan the QR code on the screen with your phone (or open %s on it)", who, short_url);
    droid_show(msg);
    droid_log("web check: a %s sign-in code asked on the page (%s)", who, qr_ok ? "QR code on screen" : "no QR code");
    struct timespec start;
    clock_gettime(CLOCK_REALTIME, &start);
    pthread_mutex_lock(&lock);
    for (int step = 1; !ready && 5 * step <= seconds; step++) {
        struct timespec until = start;
        until.tv_sec += 5 * step;
        while (!ready)
            if (pthread_cond_timedwait(&cond, &lock, &until) == ETIMEDOUT) break;
        if (!ready && step % 4 == 0 && !page_fetched) {
            pthread_mutex_unlock(&lock);
            droid_show(msg);
            pthread_mutex_lock(&lock);
        }
    }
    const int got = ready && strlen(result) < room;
    if (got) memcpy(out, result, strlen(result) + 1);
    memset(result, 0, sizeof(result));
    page_path[0] = 0;
    code_mode = 0;
    qr_on = 0;
    qr_ver++;
    pthread_mutex_unlock(&lock);
    droid_log("web check: the %s sign-in code: %s", who, got ? "given on the page" : "none in time");
    return got;
}

int droid_page_active(int seconds) { return server_up && last_poll && mono_s() - last_poll <= seconds; }

int droid_page_ask(const char *prompt, char *out, size_t room, int seconds) {
    if (!droid_page_active(20)) return -1; // (no page open: the caller asks another way)
    pthread_mutex_lock(&lock);
    snprintf(ask_prompt, sizeof(ask_prompt), "%s", prompt);
    ask_answer[0] = 0;
    ask_ready = 0;
    ask_on = 1;
    const long until = mono_s() + seconds;
    int gone = 0;
    while (!ask_ready && mono_s() < until) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_sec += 2;
        pthread_cond_timedwait(&cond, &lock, &t);
        if (!ask_ready && mono_s() - last_poll > 45) { // (the page was closed: asked another way)
            gone = 1;
            break;
        }
    }
    const int got = ask_ready && strlen(ask_answer) < room;
    if (got) memcpy(out, ask_answer, strlen(ask_answer) + 1);
    ask_on = ask_ready = 0;
    memset(ask_answer, 0, sizeof(ask_answer));
    pthread_mutex_unlock(&lock);
    droid_log("web check: a text asked on the page: %s", got ? "answered (its length only is logged)" : gone ? "the page closed" : "no answer in time");
    return got ? 1 : gone ? -1 : 0;
}

int droid_web_redirect_set(const char *target_url, char *short_url, size_t room) {
    if (!target_url || strncmp(target_url, "https://", 8) != 0 || strlen(target_url) >= sizeof(redirect_url)) return 0;
    if (!server_start()) return 0;
    char lan[64] = "";
    lan_address(lan, sizeof(lan));
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "http://%s:%d/", lan[0] ? lan : "127.0.0.1", CHECK_PORT);
    if (short_url && room) snprintf(short_url, room, "%s", tmp);

    uint8_t mods[QR_MAX_SIZE * QR_MAX_SIZE];
    int n = 0;
    int qr_ok = qr_encode(tmp, mods, &n);
    pthread_mutex_lock(&lock);
    snprintf(redirect_url, sizeof(redirect_url), "%s", target_url);
    if (qr_ok && n > 0 && n <= QR_MAX_SIZE) {
        memcpy(qr_mod, mods, sizeof(qr_mod));
        qr_n = n;
        qr_on = 1;
    } else {
        qr_on = 0;
    }
    qr_ver++;
    pthread_mutex_unlock(&lock);
    return 1;
}

void droid_web_redirect_clear(void) {
    pthread_mutex_lock(&lock);
    redirect_url[0] = 0;
    qr_on = 0;
    qr_ver++;
    pthread_mutex_unlock(&lock);
}
