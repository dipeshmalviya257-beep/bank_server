/*
 * Bank Management System - C backend + local web server
 * -----------------------------------------------------
 * Pure C (POSIX sockets). No external libraries.
 *   - Tiny HTTP/1.1 server (one request at a time, bound to 127.0.0.1)
 *   - JSON API for accounts, deposits, withdrawals, transfers, interest
 *   - Binary file persistence (bank.dat)
 *   - Serves the web UI from web/index.html
 *
 * Build:  make          Run:  ./bank [port]      Open: http://localhost:8080
 *
 * Educational project: PINs are hashed with a salted djb2 (NOT production
 * grade), and there is no TLS. Keep it on localhost.
 */
#define _GNU_SOURCE
#ifdef _WIN32
  #define __USE_MINGW_ANSI_STDIO 1
  #define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include <signal.h>

/* ---------- portability: Windows (Winsock) and Linux/macOS (POSIX) ---------- */
#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  typedef SOCKET sock_t;
  typedef int    sockret_t;
  #define BAD_SOCK     INVALID_SOCKET
  #define CLOSESOCK    closesocket
  #define SEND_FLAGS   0
#else
  #include <unistd.h>
  #include <sys/time.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  typedef int     sock_t;
  typedef ssize_t sockret_t;
  #define BAD_SOCK     (-1)
  #define CLOSESOCK    close
  #ifdef MSG_NOSIGNAL
    #define SEND_FLAGS MSG_NOSIGNAL
  #else
    #define SEND_FLAGS 0
  #endif
#endif

/* case-insensitive substring search (strcasestr is not on Windows) */
static const char *ci_find(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return hay;
    }
    return NULL;
}

#define MAX_ACC   1000
#define MAX_TX    50000
#define BUF_SIZE  16384
#define DB_FILE   "bank.dat"
#define WEB_FILE  "web/index.html"
#define FIRST_ID  1001
#define SAVINGS_RATE_PCT 4   /* annual, applied monthly via /api/interest */

/* ---------- data model ---------- */
typedef struct {
    int       id;
    char      name[48];
    char      type[16];          /* "savings" | "current" */
    unsigned long pin_hash;
    long long balance;           /* stored in paise/cents to avoid float errors */
    int       active;
    time_t    created;
} Account;

typedef struct {
    int       id;
    int       acc;
    char      kind[16];          /* open, deposit, withdraw, transfer_in, transfer_out, interest */
    long long amount;
    long long balance_after;
    int       other;             /* counter-party account for transfers, else 0 */
    time_t    ts;
} Tx;

typedef struct { int n_acc, n_tx, next_acc, next_tx; } Header;

static Account accounts[MAX_ACC];
static Tx      txs[MAX_TX];
static Header  hdr = {0, 0, FIRST_ID, 1};

/* ---------- persistence ---------- */
static void db_save(void) {
    FILE *f = fopen(DB_FILE, "wb");
    if (!f) { perror("save"); return; }
    fwrite(&hdr, sizeof hdr, 1, f);
    fwrite(accounts, sizeof(Account), hdr.n_acc, f);
    fwrite(txs, sizeof(Tx), hdr.n_tx, f);
    fclose(f);
}

static void db_load(void) {
    FILE *f = fopen(DB_FILE, "rb");
    if (!f) return;
    Header h;
    if (fread(&h, sizeof h, 1, f) == 1 && h.n_acc <= MAX_ACC && h.n_tx <= MAX_TX) {
        if (fread(accounts, sizeof(Account), h.n_acc, f) == (size_t)h.n_acc &&
            fread(txs, sizeof(Tx), h.n_tx, f) == (size_t)h.n_tx)
            hdr = h;
        else
            fprintf(stderr, "warning: %s is corrupt, starting fresh\n", DB_FILE);
    }
    fclose(f);
}

/* ---------- small helpers ---------- */
typedef struct { char *d; size_t len, cap; } SB;

static void sb_init(SB *s) { s->cap = 4096; s->len = 0; s->d = malloc(s->cap); s->d[0] = 0; }

static void sb_add(SB *s, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    while (s->len + n + 1 > s->cap) s->cap *= 2;
    s->d = realloc(s->d, s->cap);
    vsnprintf(s->d + s->len, n + 1, fmt, ap);
    s->len += n;
    va_end(ap);
}

static void sb_json_str(SB *s, const char *str) {
    sb_add(s, "\"");
    for (; *str; str++) {
        unsigned char c = (unsigned char)*str;
        if (c == '"' || c == '\\') sb_add(s, "\\%c", c);
        else if (c < 0x20)         sb_add(s, "\\u%04x", c);
        else                       sb_add(s, "%c", c);
    }
    sb_add(s, "\"");
}

static unsigned long hash_pin(const char *pin) {
    unsigned long h = 5381;
    const char *salt = "bms-c-salt:";
    for (const char *p = salt; *p; p++) h = h * 33 + (unsigned char)*p;
    for (const char *p = pin;  *p; p++) h = h * 33 + (unsigned char)*p;
    return h;
}

static void url_decode(char *dst, const char *src, size_t max) {
    size_t i = 0;
    while (*src && i + 1 < max) {
        if (*src == '+') { dst[i++] = ' '; src++; }
        else if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hex[3] = { src[1], src[2], 0 };
            dst[i++] = (char)strtol(hex, NULL, 16);
            src += 3;
        } else dst[i++] = *src++;
    }
    dst[i] = 0;
}

/* get "key" from a=1&b=2 style string; returns 1 if found */
static int get_param(const char *qs, const char *key, char *out, size_t max) {
    size_t kl = strlen(key);
    const char *p = qs;
    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            const char *v = p + kl + 1;
            size_t n = strcspn(v, "&");
            char *tmp = malloc(n + 1);
            memcpy(tmp, v, n); tmp[n] = 0;
            url_decode(out, tmp, max);
            free(tmp);
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    out[0] = 0;
    return 0;
}

/* "1234.56" -> 123456 ; returns -1 if invalid / non-positive / absurd */
static long long parse_money(const char *s) {
    char *end;
    if (!*s) return -1;
    double v = strtod(s, &end);
    if (*end || v <= 0 || v > 1e9) return -1;
    return (long long)(v * 100.0 + 0.5);
}

static Account *find_acc(int id) {
    for (int i = 0; i < hdr.n_acc; i++)
        if (accounts[i].id == id && accounts[i].active) return &accounts[i];
    return NULL;
}

static void add_tx(int acc, const char *kind, long long amt, long long bal, int other) {
    if (hdr.n_tx >= MAX_TX) return;
    Tx *t = &txs[hdr.n_tx++];
    t->id = hdr.next_tx++;
    t->acc = acc;
    snprintf(t->kind, sizeof t->kind, "%s", kind);
    t->amount = amt;
    t->balance_after = bal;
    t->other = other;
    t->ts = time(NULL);
}

static int fail(SB *o, int code, const char *msg) {
    o->len = 0;
    sb_add(o, "{\"ok\":false,\"error\":");
    sb_json_str(o, msg);
    sb_add(o, "}");
    return code;
}

static int ok_msg(SB *o, const char *msg) {
    sb_add(o, "{\"ok\":true,\"message\":");
    sb_json_str(o, msg);
    sb_add(o, "}");
    return 200;
}

static int valid_pin_format(const char *p) {
    if (strlen(p) != 4) return 0;
    for (int i = 0; i < 4; i++) if (!isdigit((unsigned char)p[i])) return 0;
    return 1;
}

static int check_pin(Account *a, const char *pin) {
    return valid_pin_format(pin) && a->pin_hash == hash_pin(pin);
}

/* ---------- API handlers ---------- */
static int api_list(SB *o) {
    sb_add(o, "{\"ok\":true,\"accounts\":[");
    int first = 1;
    for (int i = 0; i < hdr.n_acc; i++) {
        Account *a = &accounts[i];
        if (!a->active) continue;
        if (!first) sb_add(o, ",");
        first = 0;
        sb_add(o, "{\"id\":%d,\"name\":", a->id);
        sb_json_str(o, a->name);
        sb_add(o, ",\"type\":\"%s\",\"balance\":%lld,\"created\":%lld}",
               a->type, a->balance, (long long)a->created);
    }
    sb_add(o, "]}");
    return 200;
}

static int api_create(const char *body, SB *o) {
    char name[64], type[16], pin[16], dep[32];
    get_param(body, "name", name, sizeof name);
    get_param(body, "type", type, sizeof type);
    get_param(body, "pin", pin, sizeof pin);
    get_param(body, "deposit", dep, sizeof dep);

    /* trim name */
    char *n = name;
    while (isspace((unsigned char)*n)) n++;
    size_t l = strlen(n);
    while (l && isspace((unsigned char)n[l - 1])) n[--l] = 0;

    if (l < 2 || l >= sizeof(accounts[0].name)) return fail(o, 400, "Name must be 2-47 characters.");
    if (strcmp(type, "savings") && strcmp(type, "current")) return fail(o, 400, "Type must be savings or current.");
    if (!valid_pin_format(pin)) return fail(o, 400, "PIN must be exactly 4 digits.");
    long long cents = parse_money(dep);
    if (cents < 50000) return fail(o, 400, "Opening deposit must be at least 500.00.");
    if (hdr.n_acc >= MAX_ACC) return fail(o, 400, "Bank is full (account limit reached).");

    Account *a = &accounts[hdr.n_acc++];
    a->id = hdr.next_acc++;
    snprintf(a->name, sizeof a->name, "%s", n);
    snprintf(a->type, sizeof a->type, "%s", type);
    a->pin_hash = hash_pin(pin);
    a->balance = cents;
    a->active = 1;
    a->created = time(NULL);
    add_tx(a->id, "open", cents, cents, 0);
    db_save();

    sb_add(o, "{\"ok\":true,\"id\":%d,\"message\":\"Account %d opened.\"}", a->id, a->id);
    return 200;
}

static int api_deposit(const char *body, SB *o) {
    char acc[16], amt[32];
    get_param(body, "acc", acc, sizeof acc);
    get_param(body, "amount", amt, sizeof amt);
    Account *a = find_acc(atoi(acc));
    if (!a) return fail(o, 404, "Account not found.");
    long long c = parse_money(amt);
    if (c < 0) return fail(o, 400, "Enter a valid positive amount.");
    a->balance += c;
    add_tx(a->id, "deposit", c, a->balance, 0);
    db_save();
    return ok_msg(o, "Deposit successful.");
}

static int api_withdraw(const char *body, SB *o) {
    char acc[16], amt[32], pin[16];
    get_param(body, "acc", acc, sizeof acc);
    get_param(body, "amount", amt, sizeof amt);
    get_param(body, "pin", pin, sizeof pin);
    Account *a = find_acc(atoi(acc));
    if (!a) return fail(o, 404, "Account not found.");
    if (!check_pin(a, pin)) return fail(o, 403, "Incorrect PIN.");
    long long c = parse_money(amt);
    if (c < 0) return fail(o, 400, "Enter a valid positive amount.");
    if (c > a->balance) return fail(o, 400, "Insufficient balance.");
    a->balance -= c;
    add_tx(a->id, "withdraw", c, a->balance, 0);
    db_save();
    return ok_msg(o, "Withdrawal successful.");
}

static int api_transfer(const char *body, SB *o) {
    char from[16], to[16], amt[32], pin[16];
    get_param(body, "from", from, sizeof from);
    get_param(body, "to", to, sizeof to);
    get_param(body, "amount", amt, sizeof amt);
    get_param(body, "pin", pin, sizeof pin);
    Account *a = find_acc(atoi(from));
    Account *b = find_acc(atoi(to));
    if (!a) return fail(o, 404, "Source account not found.");
    if (!b) return fail(o, 404, "Destination account not found.");
    if (a == b) return fail(o, 400, "Cannot transfer to the same account.");
    if (!check_pin(a, pin)) return fail(o, 403, "Incorrect PIN.");
    long long c = parse_money(amt);
    if (c < 0) return fail(o, 400, "Enter a valid positive amount.");
    if (c > a->balance) return fail(o, 400, "Insufficient balance.");
    a->balance -= c;
    b->balance += c;
    add_tx(a->id, "transfer_out", c, a->balance, b->id);
    add_tx(b->id, "transfer_in",  c, b->balance, a->id);
    db_save();
    return ok_msg(o, "Transfer successful.");
}

static int api_close(const char *body, SB *o) {
    char acc[16], pin[16];
    get_param(body, "acc", acc, sizeof acc);
    get_param(body, "pin", pin, sizeof pin);
    Account *a = find_acc(atoi(acc));
    if (!a) return fail(o, 404, "Account not found.");
    if (!check_pin(a, pin)) return fail(o, 403, "Incorrect PIN.");
    if (a->balance != 0) return fail(o, 400, "Withdraw the remaining balance before closing.");
    a->active = 0;
    db_save();
    return ok_msg(o, "Account closed.");
}

static int api_login(const char *body, SB *o) {
    char acc[16], pin[16];
    get_param(body, "acc", acc, sizeof acc);
    get_param(body, "pin", pin, sizeof pin);
    Account *a = find_acc(atoi(acc));
    if (!a || !check_pin(a, pin)) return fail(o, 403, "Wrong account number or PIN.");
    sb_add(o, "{\"ok\":true,\"id\":%d,\"name\":", a->id);
    sb_json_str(o, a->name);
    sb_add(o, ",\"type\":\"%s\",\"balance\":%lld,\"created\":%lld}",
           a->type, a->balance, (long long)a->created);
    return 200;
}

static int api_interest(SB *o) {
    int count = 0;
    for (int i = 0; i < hdr.n_acc; i++) {
        Account *a = &accounts[i];
        if (!a->active || strcmp(a->type, "savings")) continue;
        long long interest = a->balance * SAVINGS_RATE_PCT / 1200;   /* monthly */
        if (interest <= 0) continue;
        a->balance += interest;
        add_tx(a->id, "interest", interest, a->balance, 0);
        count++;
    }
    db_save();
    char msg[96];
    snprintf(msg, sizeof msg, "Monthly interest (%d%% p.a.) credited to %d savings account(s).",
             SAVINGS_RATE_PCT, count);
    return ok_msg(o, msg);
}

static int api_transactions(const char *query, SB *o) {
    char acc[16];
    get_param(query, "acc", acc, sizeof acc);
    int filter = atoi(acc), shown = 0;
    sb_add(o, "{\"ok\":true,\"transactions\":[");
    for (int i = hdr.n_tx - 1; i >= 0 && shown < 100; i--) {
        Tx *t = &txs[i];
        if (filter && t->acc != filter) continue;
        if (shown++) sb_add(o, ",");
        sb_add(o, "{\"id\":%d,\"acc\":%d,\"kind\":\"%s\",\"amount\":%lld,"
                  "\"balance_after\":%lld,\"other\":%d,\"ts\":%lld}",
               t->id, t->acc, t->kind, t->amount, t->balance_after, t->other, (long long)t->ts);
    }
    sb_add(o, "]}");
    return 200;
}

/* ---------- HTTP layer ---------- */
static void send_all(sock_t fd, const char *p, size_t n) {
    while (n > 0) {
        sockret_t w = send(fd, p, (int)n, SEND_FLAGS);
        if (w <= 0) return;
        p += w; n -= (size_t)w;
    }
}

static void respond(sock_t fd, int code, const char *ctype, const char *body, size_t len) {
    const char *text = code == 200 ? "OK" : code == 400 ? "Bad Request" :
                       code == 403 ? "Forbidden" : code == 404 ? "Not Found" : "Error";
    char head[256];
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, text, ctype, len);
    send_all(fd, head, (size_t)n);
    send_all(fd, body, len);
}

static void serve_index(sock_t fd) {
    FILE *f = fopen(WEB_FILE, "rb");
    if (!f) f = fopen("../" WEB_FILE, "rb");   /* running from src/ or bin/ */
    if (!f) { const char *m = "web/index.html not found. Run ./bank from the project folder.";
              respond(fd, 404, "text/plain", m, strlen(m)); return; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char *buf = malloc((size_t)sz);
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    respond(fd, 200, "text/html; charset=utf-8", buf, got);
    free(buf);
}

static void handle(sock_t fd) {
    static char buf[BUF_SIZE + 1];
    int total = 0;
    char *hend = NULL;

    while (total < BUF_SIZE) {
        sockret_t n = recv(fd, buf + total, BUF_SIZE - total, 0);
        if (n <= 0) break;
        total += (int)n;
        buf[total] = 0;
        if ((hend = strstr(buf, "\r\n\r\n"))) break;
    }
    if (!hend) return;

    int clen = 0;
    const char *cl = ci_find(buf, "Content-Length:");
    if (cl && cl < hend) clen = atoi(cl + 15);
    int hlen = (int)(hend + 4 - buf);
    while (total - hlen < clen && total < BUF_SIZE) {
        sockret_t n = recv(fd, buf + total, BUF_SIZE - total, 0);
        if (n <= 0) break;
        total += (int)n;
    }
    buf[total] = 0;

    char method[8] = "", path[256] = "";
    sscanf(buf, "%7s %255s", method, path);
    char *body = buf + hlen;
    char *query = "";
    char *q = strchr(path, '?');
    if (q) { *q = 0; query = q + 1; }

    printf("%s %s\n", method, path);

    if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        serve_index(fd);
        return;
    }

    SB out; sb_init(&out);
    int code = 404;
    int is_get = !strcmp(method, "GET"), is_post = !strcmp(method, "POST");

    if      (is_get  && !strcmp(path, "/api/accounts"))     code = api_list(&out);
    else if (is_get  && !strcmp(path, "/api/transactions")) code = api_transactions(query, &out);
    else if (is_post && !strcmp(path, "/api/create"))       code = api_create(body, &out);
    else if (is_post && !strcmp(path, "/api/deposit"))      code = api_deposit(body, &out);
    else if (is_post && !strcmp(path, "/api/withdraw"))     code = api_withdraw(body, &out);
    else if (is_post && !strcmp(path, "/api/transfer"))     code = api_transfer(body, &out);
    else if (is_post && !strcmp(path, "/api/close"))        code = api_close(body, &out);
    else if (is_post && !strcmp(path, "/api/interest"))     code = api_interest(&out);
    else if (is_post && !strcmp(path, "/api/login"))        code = api_login(body, &out);
    else code = fail(&out, 404, "Not found.");

    respond(fd, code, "application/json", out.d, out.len);
    free(out.d);
}

int main(int argc, char **argv) {
    int port = argc > 1 ? atoi(argv[1]) : 8080;
    if (port <= 0 || port > 65535) port = 8080;
    setvbuf(stdout, NULL, _IONBF, 0);

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { fprintf(stderr, "Winsock init failed\n"); return 1; }
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    db_load();

    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == BAD_SOCK) { fprintf(stderr, "Could not create socket\n"); return 1; }
#ifndef _WIN32
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");   /* local only */
    addr.sin_port = htons((unsigned short)port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0) {
        fprintf(stderr, "Could not use port %d - is the bank already running? Try another port: bank %d\n", port, port + 1);
        return 1;
    }
    if (listen(srv, 16) < 0) { fprintf(stderr, "listen failed\n"); return 1; }

    printf("=====================================================\n");
    printf("  Bank Management System is RUNNING\n");
    printf("  Open this in your browser:  http://localhost:%d\n", port);
    printf("  (keep this window open; press Ctrl+C to stop)\n");
    printf("=====================================================\n");
    printf("Loaded %d account record(s), %d transaction(s) from %s\n", hdr.n_acc, hdr.n_tx, DB_FILE);

#ifdef _WIN32
    { char cmd[96]; snprintf(cmd, sizeof cmd, "start \"\" http://localhost:%d", port); system(cmd); }
#endif

    for (;;) {
        sock_t c = accept(srv, NULL, NULL);
        if (c == BAD_SOCK) continue;
#ifdef _WIN32
        DWORD tv = 5000;                                   /* milliseconds */
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
#else
        struct timeval tv = { 5, 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
        handle(c);
        CLOSESOCK(c);
    }
}
