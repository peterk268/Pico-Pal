/*
 * esp_link_http.c - the file manager served over the SoftAP.
 * See esp_link_http.h for the contract and docs/wifi-file-transfer.md.
 *
 * Design notes worth keeping:
 *
 *  - Uploads are RAW BODY PUTs, not multipart/form-data. The browser side can
 *    just as easily send a File object as the body of a fetch(), and that saves
 *    a multipart parser on a chip where the alternative is buffering boundary
 *    scans across 8 KB chunk boundaries. The filename rides in the query string.
 *
 *  - Every path from the network is resolved by path_resolve() and nothing else
 *    touches the filesystem. That is the single place traversal is rejected.
 *
 *  - The scratch buffer is a single shared allocation because esp_http_server
 *    dispatches handlers on ONE task; two handlers never run at once.
 */

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strcasecmp */
#include <sys/stat.h>
#include <sys/unistd.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "esp_link_http.h"
#include "esp_link_sd_fat.h"
#include "esp_link_wifi.h"   /* ESP_LINK_AP_IP, for the captive-portal redirect */

static const char *TAG = "esp_link_http";

/* Big enough that a 2 MB ROM is ~256 filesystem writes rather than thousands,
 * small enough to be affordable next to the WiFi buffers. */
#define XFER_CHUNK 8192

/* Concurrent client sockets. A browser opens several connections for one page
 * (document, then the API calls), so 2 is not enough to feel right.
 *
 * THIS IS COUPLED TO CONFIG_LWIP_MAX_SOCKETS. esp_http_server needs three
 * sockets of its own on top of these (a listener plus two for its internal UDP
 * control channel) and REFUSES TO START with ESP_ERR_INVALID_ARG (258) if the
 * lwIP budget cannot cover them. Trimming CONFIG_LWIP_MAX_SOCKETS to 6 to save
 * DRAM is exactly how that happened once already -- and because this chip's
 * console is disabled (the link owns UART0), the IDF's explanatory log message
 * goes nowhere and the RP2350 just sees a number. Hence the assert: this now
 * fails the BUILD instead of the device. */
#define HTTP_MAX_OPEN_SOCKETS 4
_Static_assert(CONFIG_LWIP_MAX_SOCKETS >= HTTP_MAX_OPEN_SOCKETS + 3,
               "CONFIG_LWIP_MAX_SOCKETS must leave 3 sockets for esp_http_server "
               "beyond HTTP_MAX_OPEN_SOCKETS, or httpd_start() returns "
               "ESP_ERR_INVALID_ARG");

static httpd_handle_t s_srv;
static uint8_t *s_buf;
static esp_link_http_stats_t s_stats;

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

bool esp_link_http_running(void) { return s_srv != NULL; }

void esp_link_http_get_stats(esp_link_http_stats_t *out) { *out = s_stats; }

/* ---------------------------------------------------------------- utilities */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decode in place. httpd_query_key_value() splits the query string but
 * deliberately does not decode it, and filenames on this card routinely contain
 * spaces, brackets and non-ASCII -- all of which arrive encoded. */
static void url_decode(char *s)
{
    char *w = s;
    for (char *r = s; *r; ++r) {
        if (*r == '%' ) {
            const int hi = hexval(r[1]);
            const int lo = hi >= 0 ? hexval(r[2]) : -1;
            if (lo >= 0) {
                *w++ = (char)((hi << 4) | lo);
                r += 2;
                continue;
            }
        }
        if (*r == '+') { *w++ = ' '; continue; }
        *w++ = *r;
    }
    *w = '\0';
}

/* Pull one query parameter, decoded, into `out`. Returns false if absent. */
static bool query_param(httpd_req_t *req, const char *key, char *out, size_t out_len)
{
    const size_t qlen = httpd_req_get_url_query_len(req) + 1;
    if (qlen <= 1 || qlen > 512) return false;
    char *q = malloc(qlen);
    if (!q) return false;
    bool ok = false;
    if (httpd_req_get_url_query_str(req, q, qlen) == ESP_OK &&
        httpd_query_key_value(q, key, out, out_len) == ESP_OK) {
        url_decode(out);
        ok = true;
    }
    free(q);
    return ok;
}

/* Turn a client-supplied path into an absolute path under the mount point, or
 * fail. THE security boundary of this server: everything that opens a file goes
 * through here.
 *
 * Rejected: anything not starting with '/', any ".." component (the classic
 * traversal), embedded NULs (handled by C strings), and anything that would
 * overflow the buffer. A bare "/" maps to the mount point itself. */
static bool path_resolve(const char *in, char *out, size_t out_len)
{
    if (!in || in[0] != '/') return false;

    /* Reject ".." as a whole path component, not as a substring: a file
     * legitimately named "..thing" or "a..b" is not a traversal. */
    for (const char *p = in; *p; ++p) {
        if (p[0] == '.' && p[1] == '.' &&
            (p == in || p[-1] == '/') &&
            (p[2] == '/' || p[2] == '\0')) {
            return false;
        }
    }

    const size_t mount_len = strlen(ESP_LINK_SD_MOUNT);
    const size_t in_len    = strlen(in);
    /* Strip a lone trailing slash so "/dir/" and "/dir" behave identically. */
    size_t use_len = (in_len > 1 && in[in_len - 1] == '/') ? in_len - 1 : in_len;
    if (mount_len + use_len + 1 > out_len) return false;

    memcpy(out, ESP_LINK_SD_MOUNT, mount_len);
    memcpy(out + mount_len, in, use_len);
    out[mount_len + use_len] = '\0';
    return true;
}

static esp_err_t fail(httpd_req_t *req, const char *status, const char *msg)
{
    s_stats.errors++;
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

/* JSON string escaping. Filenames on a FAT card can contain quotes and
 * backslashes, and macOS rewrites characters FAT cannot store into the Unicode
 * private-use area -- those pass through as raw UTF-8 bytes, which is correct:
 * the browser renders what the card actually holds. */
static void json_escape(const char *s, char *out, size_t out_len)
{
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && w + 7 < out_len; ++p) {
        if (*p == '"' || *p == '\\') {
            out[w++] = '\\';
            out[w++] = (char)*p;
        } else if (*p < 0x20) {
            w += (size_t)snprintf(&out[w], out_len - w, "\\u%04x", *p);
        } else {
            out[w++] = (char)*p;
        }
    }
    out[w] = '\0';
}

/* -------------------------------------------------------------- the handlers */

static esp_err_t h_index(httpd_req_t *req)
{
    s_stats.requests++;
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, (const char *)index_html_start,
                           index_html_end - index_html_start - 1);
}

static esp_err_t h_list(httpd_req_t *req)
{
    s_stats.requests++;
    char rel[256] = "/";
    query_param(req, "p", rel, sizeof(rel));

    char path[300];
    if (!path_resolve(rel, path, sizeof(path))) {
        return fail(req, "400 Bad Request", "bad path");
    }

    DIR *d = opendir(path);
    if (!d) return fail(req, "404 Not Found", "no such folder");

    uint32_t total_kib = 0, free_kib = 0;
    esp_link_sd_fat_usage(&total_kib, &free_kib);

    httpd_resp_set_type(req, "application/json");
    char head[128];
    snprintf(head, sizeof(head), "{\"total_kib\":%u,\"free_kib\":%u,\"e\":[",
             (unsigned)total_kib, (unsigned)free_kib);
    httpd_resp_sendstr_chunk(req, head);

    bool first = true;
    struct dirent *ent;
    char esc[600];
    char item[900];
    while ((ent = readdir(d)) != NULL) {
        /* stat() per entry is the only way to get a size, and on FatFs it is a
         * directory-entry lookup rather than a seek, so the cost is acceptable
         * for the folder sizes this device holds. */
        char full[560];
        snprintf(full, sizeof(full), "%s/%s", path, ent->d_name);
        struct stat st;
        const bool have = (stat(full, &st) == 0);
        const bool isdir = (ent->d_type == DT_DIR);

        json_escape(ent->d_name, esc, sizeof(esc));
        snprintf(item, sizeof(item), "%s{\"n\":\"%s\",\"d\":%d,\"s\":%lld,\"t\":%lld}",
                 first ? "" : ",", esc, isdir ? 1 : 0,
                 (long long)(have && !isdir ? st.st_size : 0),
                 (long long)(have ? st.st_mtime : 0));
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    closedir(d);

    httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/* Content-Type from the extension. Only needed for the INLINE path -- a
 * download is octet-stream by definition -- but it is what lets the browser
 * render a photo in place instead of asking the user to save it. */
static const char *mime_for(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    if (!strcasecmp(dot, ".png"))  return "image/png";
    if (!strcasecmp(dot, ".jpg") ||
        !strcasecmp(dot, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(dot, ".gif"))  return "image/gif";
    if (!strcasecmp(dot, ".bmp"))  return "image/bmp";
    if (!strcasecmp(dot, ".webp")) return "image/webp";
    if (!strcasecmp(dot, ".txt"))  return "text/plain; charset=utf-8";
    if (!strcasecmp(dot, ".json")) return "application/json";
    return "application/octet-stream";
}

/* Percent-encode for the RFC 5987 filename* parameter. Filenames on this card
 * are UTF-8 and routinely contain spaces and non-ASCII, neither of which is
 * legal raw in a header value. */
static void pct_encode(const char *s, char *out, size_t out_len)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && w + 4 < out_len; ++p) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '_' || *p == '~') {
            out[w++] = (char)*p;
        } else {
            out[w++] = '%';
            out[w++] = hex[*p >> 4];
            out[w++] = hex[*p & 0x0F];
        }
    }
    out[w] = '\0';
}

static esp_err_t h_download(httpd_req_t *req)
{
    s_stats.requests++;
    char rel[256];
    if (!query_param(req, "p", rel, sizeof(rel))) {
        return fail(req, "400 Bad Request", "missing p");
    }
    char path[300];
    if (!path_resolve(rel, path, sizeof(path))) {
        return fail(req, "400 Bad Request", "bad path");
    }
    /* v=1 => render in the browser (the photo viewer); otherwise save to disk. */
    char view[8] = "";
    const bool inline_view = query_param(req, "v", view, sizeof(view)) && view[0] == '1';

    FILE *f = fopen(path, "rb");
    if (!f) return fail(req, "404 Not Found", "no such file");

    /* NO Content-Length HEADER HERE. httpd_resp_send_chunk() sends the body with
     * Transfer-Encoding: chunked, and a response carrying BOTH chunked encoding
     * and a Content-Length is a fatal framing error under RFC 7230 -- recipients
     * must reject it. Safari duly did, which is what "cannot parse" on every
     * file click was. The cost of streaming is that the browser cannot show a
     * download percentage; correct framing is worth more than that. */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : "file";

    if (inline_view) {
        httpd_resp_set_type(req, mime_for(path));
    } else {
        httpd_resp_set_type(req, "application/octet-stream");
        /* Both forms: a quote-stripped ASCII fallback for old clients, and the
         * RFC 5987 encoded form that actually survives spaces and non-ASCII. */
        char ascii[160];
        size_t a = 0;
        for (const char *q = base; *q && a + 1 < sizeof(ascii); ++q) {
            ascii[a++] = (*q == '"' || *q == '\\' || (unsigned char)*q < 0x20) ? '_' : *q;
        }
        ascii[a] = '\0';

        char enc[520];
        pct_encode(base, enc, sizeof(enc));

        /* Sized so the compiler can prove no truncation: 22 + ascii(159) + 20
         * + enc(519) + NUL = 721. */
        char disp[800];
        snprintf(disp, sizeof(disp),
                 "attachment; filename=\"%s\"; filename*=UTF-8''%s", ascii, enc);
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
    }

    size_t n;
    esp_err_t err = ESP_OK;
    while ((n = fread(s_buf, 1, XFER_CHUNK, f)) > 0) {
        if (httpd_resp_send_chunk(req, (const char *)s_buf, n) != ESP_OK) {
            err = ESP_FAIL;   /* client hung up mid-download */
            break;
        }
        s_stats.bytes_down += n;
    }
    fclose(f);
    if (err != ESP_OK) {
        return ESP_FAIL;      /* socket is already gone; do not touch it */
    }
    s_stats.files_down++;
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t h_upload(httpd_req_t *req)
{
    s_stats.requests++;
    char rel[256];
    if (!query_param(req, "p", rel, sizeof(rel))) {
        return fail(req, "400 Bad Request", "missing p");
    }
    char path[300];
    if (!path_resolve(rel, path, sizeof(path))) {
        return fail(req, "400 Bad Request", "bad path");
    }

    FILE *f = fopen(path, "wb");
    if (!f) return fail(req, "500 Internal Server Error", "cannot create file");

    int remaining = req->content_len;
    bool ok = true;
    while (remaining > 0) {
        const int want = remaining < XFER_CHUNK ? remaining : XFER_CHUNK;
        const int got = httpd_req_recv(req, (char *)s_buf, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (got <= 0) { ok = false; break; }
        if (fwrite(s_buf, 1, (size_t)got, f) != (size_t)got) { ok = false; break; }
        s_stats.bytes_up += (uint32_t)got;
        remaining -= got;
    }
    fclose(f);

    if (!ok) {
        /* A partial file is worse than no file: it looks like a real ROM or
         * song until it is played. Remove it. */
        unlink(path);
        return fail(req, "500 Internal Server Error", "write failed");
    }
    s_stats.files_up++;
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

static esp_err_t h_mkdir(httpd_req_t *req)
{
    s_stats.requests++;
    char rel[256];
    char path[300];
    if (!query_param(req, "p", rel, sizeof(rel)) ||
        !path_resolve(rel, path, sizeof(path))) {
        return fail(req, "400 Bad Request", "bad path");
    }
    if (mkdir(path, 0777) != 0) {
        return fail(req, "500 Internal Server Error", "mkdir failed");
    }
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

static esp_err_t h_delete(httpd_req_t *req)
{
    s_stats.requests++;
    char rel[256];
    char path[300];
    if (!query_param(req, "p", rel, sizeof(rel)) ||
        !path_resolve(rel, path, sizeof(path))) {
        return fail(req, "400 Bad Request", "bad path");
    }
    struct stat st;
    if (stat(path, &st) != 0) return fail(req, "404 Not Found", "no such entry");

    /* Directories are only removed when empty -- rmdir's own rule. Recursive
     * delete is deliberately not offered: one mis-click on a phone should not
     * be able to erase a card's worth of ROMs. */
    const int rc = S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
    if (rc != 0) return fail(req, "500 Internal Server Error", "delete failed");
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

static esp_err_t h_rename(httpd_req_t *req)
{
    s_stats.requests++;
    char rel[256], rel2[256], from[300], to[300];
    if (!query_param(req, "p", rel, sizeof(rel)) ||
        !query_param(req, "t", rel2, sizeof(rel2)) ||
        !path_resolve(rel, from, sizeof(from)) ||
        !path_resolve(rel2, to, sizeof(to))) {
        return fail(req, "400 Bad Request", "bad path");
    }
    if (rename(from, to) != 0) {
        return fail(req, "500 Internal Server Error", "rename failed");
    }
    httpd_resp_sendstr(req, "ok");
    return ESP_OK;
}

/* Captive portal: phones probe a known URL after associating and show a "sign
 * in to network" sheet if the answer is a redirect. Sending them to the file
 * manager turns that nag into the feature. */
static esp_err_t h_notfound(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://" ESP_LINK_AP_IP "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* ------------------------------------------------------------------ lifetime */

static const httpd_uri_t s_routes[] = {
    { .uri = "/",           .method = HTTP_GET,  .handler = h_index    },
    { .uri = "/api/ls",     .method = HTTP_GET,  .handler = h_list     },
    { .uri = "/api/dl",     .method = HTTP_GET,  .handler = h_download },
    { .uri = "/api/up",     .method = HTTP_POST, .handler = h_upload   },
    { .uri = "/api/mkdir",  .method = HTTP_POST, .handler = h_mkdir    },
    { .uri = "/api/rm",     .method = HTTP_POST, .handler = h_delete   },
    { .uri = "/api/mv",     .method = HTTP_POST, .handler = h_rename   },
};

int32_t esp_link_http_start(void)
{
    if (s_srv) return 0;
    if (!esp_link_sd_fat_mounted()) return ESP_ERR_INVALID_STATE;

    s_buf = malloc(XFER_CHUNK);
    if (!s_buf) return ESP_ERR_NO_MEM;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    /* The stack has to carry FatFs's own frames plus our path buffers. The
     * default 4 KB is not enough once a directory listing is nesting stat()
     * calls under a chunked response. */
    cfg.stack_size       = 8192;
    cfg.max_uri_handlers = sizeof(s_routes) / sizeof(s_routes[0]) + 2;
    cfg.max_open_sockets = HTTP_MAX_OPEN_SOCKETS;
    cfg.lru_purge_enable = true;
    /* A phone that walks out of range mid-upload must not hold the one server
     * task forever -- and these timeouts bound how long httpd_stop() can take,
     * which the RP2350 is waiting on at the end of every session. Three seconds
     * is comfortably inside its SD_GIVE window. */
    cfg.recv_wait_timeout = 3;
    cfg.send_wait_timeout = 3;

    esp_err_t err = httpd_start(&s_srv, &cfg);
    if (err != ESP_OK) {
        free(s_buf);
        s_buf = NULL;
        s_srv = NULL;
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return (int32_t)err;
    }

    for (size_t i = 0; i < sizeof(s_routes) / sizeof(s_routes[0]); ++i) {
        httpd_register_uri_handler(s_srv, &s_routes[i]);
    }
    httpd_register_err_handler(s_srv, HTTPD_404_NOT_FOUND, &h_notfound);

    memset(&s_stats, 0, sizeof(s_stats));
    ESP_LOGI(TAG, "file manager up on http://%s/", ESP_LINK_AP_IP);
    return 0;
}

void esp_link_http_stop(void)
{
    if (s_srv) {
        /* Blocks until the server task is joined, which is what guarantees no
         * handler is still holding the SPI bus when the lease ends. */
        httpd_stop(s_srv);
        s_srv = NULL;
    }
    if (s_buf) {
        free(s_buf);
        s_buf = NULL;
    }
}
