// SD card file browser over the update Wi-Fi: list, view, download and delete the vision
// board's photos without taking the card out of the sealed box. Served by the updater's HTTP
// server (wifi_ota.c), so it exists only while the update window is open (power-on boots).
//
//   http://192.168.4.1/files/        list the card in a browser (?view=grid shows the photos)
//   GET    /files/<path>             view a file (photos and CSV open in the browser)
//   GET    /files/<path>?dl=1        download it
//   DELETE /files/<path>             delete a file, or an empty folder (the page's buttons)
//   GET    /files/<dir>/?list=txt    plain list, one "name<TAB>bytes<TAB>f|d" per line
//                                    (sd_download.ps1 uses this)
//
// Safe alongside the vision pipeline: FatFs locks the volume per call, and storage.c picks the
// next photo number by scanning the card at boot, so deleted photos don't confuse it.
// Deleting img*.jpg leaves their rows in results.csv; sort_photos.py skips missing photos.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <ctype.h>
#include <inttypes.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_vfs_fat.h"
#include "sd_files.h"

#define SD_ROOT         "/sdcard"       // must match STORAGE_MOUNT_POINT (main/storage.h)
#define URL_PREFIX      "/files"
#define MAX_REL         256             // longest path under the card
#define FILE_CHUNK      8192            // file download buffer
#define OUT_CAP         4096            // page output buffer, sent as one HTTP chunk when full

static const char *TAG = "sd_files";

// The server runs one request handler at a time (one task), so these can be static.
static char s_rel[MAX_REL];             // decoded path under the card, starts with '/'
static char s_full[MAX_REL + 16];       // SD_ROOT + s_rel, no trailing '/'
static char s_enc[3 * MAX_REL + 1];     // URL-encoded name for links
static char s_esc[6 * MAX_REL + 1];     // HTML-escaped name for display
static char s_hdr[MAX_REL + 64];        // Location / Content-Disposition values
static char s_line[4096];
static char s_out[OUT_CAP];
static size_t s_out_len;
static esp_err_t s_out_err;

typedef struct {
    char *name;
    bool dir;
    long long size;
} entry_t;

// ---------------------------------------------------------------- small helpers

static esp_err_t reply(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

static esp_err_t redirect(httpd_req_t *req, const char *location)
{
    strlcpy(s_hdr, location, sizeof(s_hdr));
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", s_hdr);
    return httpd_resp_send(req, NULL, 0);
}

// Percent-encodes everything except unreserved characters and '/'. Quotes are encoded too,
// so the result is safe inside HTML attributes and JS strings.
static const char *url_encode(const char *in)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *in && n + 4 < sizeof(s_enc); in++) {
        unsigned char c = (unsigned char)*in;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            s_enc[n++] = (char)c;
        } else {
            s_enc[n++] = '%';
            s_enc[n++] = hex[c >> 4];
            s_enc[n++] = hex[c & 15];
        }
    }
    s_enc[n] = '\0';
    return s_enc;
}

static const char *html_escape(const char *in)
{
    size_t n = 0;
    for (; *in && n + 7 < sizeof(s_esc); in++) {
        const char *rep = NULL;
        switch (*in) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        }
        if (rep) {
            n += strlcpy(s_esc + n, rep, sizeof(s_esc) - n);
        } else {
            s_esc[n++] = *in;
        }
    }
    s_esc[n] = '\0';
    return s_esc;
}

static const char *human_size(long long bytes, char *buf, size_t cap)
{
    if (bytes < 1024) {
        snprintf(buf, cap, "%lld B", bytes);
    } else if (bytes < 1024 * 1024) {
        snprintf(buf, cap, "%.1f KB", bytes / 1024.0);
    } else if (bytes < 1024LL * 1024 * 1024) {
        snprintf(buf, cap, "%.1f MB", bytes / (1024.0 * 1024));
    } else {
        snprintf(buf, cap, "%.2f GB", bytes / (1024.0 * 1024 * 1024));
    }
    return buf;
}

// Buffered page output: many small pieces go out as a few HTTP chunks.
static void out_begin(void)
{
    s_out_len = 0;
    s_out_err = ESP_OK;
}

static void out_flush(httpd_req_t *req)
{
    if (s_out_len > 0 && s_out_err == ESP_OK) {
        s_out_err = httpd_resp_send_chunk(req, s_out, s_out_len);
    }
    s_out_len = 0;
}

static void out_str(httpd_req_t *req, const char *s)
{
    size_t n = strlen(s);
    while (n > 0) {
        if (s_out_len == OUT_CAP) {
            out_flush(req);
        }
        size_t k = OUT_CAP - s_out_len;
        if (k > n) {
            k = n;
        }
        memcpy(s_out + s_out_len, s, k);
        s_out_len += k;
        s += k;
        n -= k;
    }
}

static void out_printf(httpd_req_t *req, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_line, sizeof(s_line), fmt, ap);
    va_end(ap);
    out_str(req, s_line);
}

static esp_err_t out_end(httpd_req_t *req)
{
    out_flush(req);
    if (s_out_err == ESP_OK) {
        s_out_err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return s_out_err;
}

// ---------------------------------------------------------------- paths

// req->uri "/files/a%20b.jpg?dl=1" -> s_rel "/a b.jpg", s_full "/sdcard/a b.jpg".
// False if the path is malformed or tries to leave the card ("..").
static bool parse_path(httpd_req_t *req, bool *dir_url)
{
    const char *p = req->uri + strlen(URL_PREFIX);
    size_t n = 0;
    while (*p && *p != '?' && *p != '#') {
        char c = *p++;
        if (c == '%' && isxdigit((unsigned char)p[0]) && isxdigit((unsigned char)p[1])) {
            char hex[3] = { p[0], p[1], '\0' };
            c = (char)strtol(hex, NULL, 16);
            p += 2;
        }
        if (c == '\0' || c == '\\' || n + 1 >= sizeof(s_rel)) {
            return false;
        }
        s_rel[n++] = c;
    }
    s_rel[n] = '\0';
    if (n == 0 || s_rel[0] != '/') {
        return false;
    }
    // Reject any ".." segment.
    for (const char *seg = s_rel; seg != NULL; seg = strchr(seg + 1, '/')) {
        if (strncmp(seg, "/..", 3) == 0 && (seg[3] == '/' || seg[3] == '\0')) {
            return false;
        }
    }
    *dir_url = s_rel[n - 1] == '/';

    snprintf(s_full, sizeof(s_full), "%s%s", SD_ROOT, s_rel);
    size_t len = strlen(s_full);
    while (len > strlen(SD_ROOT) && s_full[len - 1] == '/') {
        s_full[--len] = '\0';
    }
    return true;
}

static bool query_flag(httpd_req_t *req, const char *key, char *val, size_t cap)
{
    char q[64];
    return httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
           httpd_query_key_value(q, key, val, cap) == ESP_OK;
}

// ---------------------------------------------------------------- directory listing

static int cmp_entries(const void *a, const void *b)
{
    const entry_t *x = a;
    const entry_t *y = b;
    if (x->dir != y->dir) {
        return x->dir ? -1 : 1;     // folders first
    }
    return strcasecmp(y->name, x->name);    // then newest photo (highest number) first
}

static void free_entries(entry_t *e, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(e[i].name);
    }
    free(e);
}

static const char PAGE_HEAD[] =
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>CrowBox SD card</title><style>"
    "body{font-family:system-ui,sans-serif;margin:16px;background:#fafafa;color:#222}"
    "table{border-collapse:collapse;width:100%;max-width:900px}"
    "td,th{padding:6px 8px;border-bottom:1px solid #ddd;text-align:left;vertical-align:middle}"
    "td.r{text-align:right;white-space:nowrap}"
    "img{display:block;max-width:240px;margin-top:4px;border:1px solid #ccc}"
    "button{margin:2px}.bar{margin:10px 0}a{color:#0645ad}"
    "@media(prefers-color-scheme:dark){body{background:#1b1b1b;color:#ddd}"
    "td,th{border-color:#333}a{color:#8ab4f8}}"
    "</style><script>"
    "function sel(){return [...document.querySelectorAll('input.f:checked')].map(c=>c.value)}"
    "function all(on){document.querySelectorAll('input.f').forEach(c=>c.checked=on)}"
    "async function del(list){"
    "if(!list.length){alert('Nothing selected');return}"
    "if(!confirm('Delete '+list.length+' file(s) from the SD card? This can\\'t be undone.'))return;"
    "for(const f of list){const r=await fetch(f,{method:'DELETE'});"
    "if(!r.ok){alert('Couldn\\'t delete '+decodeURIComponent(f)+': '+await r.text());break}}"
    "location.reload()}"
    "</script></head><body>";

static esp_err_t list_dir(httpd_req_t *req)
{
    char val[8];
    bool txt = query_flag(req, "list", val, sizeof(val)) && strcmp(val, "txt") == 0;
    bool grid = query_flag(req, "view", val, sizeof(val)) && strcmp(val, "grid") == 0;

    DIR *dir = opendir(s_full);
    if (dir == NULL) {
        return reply(req, "503 Service Unavailable",
                     "can't open that folder: no SD card, or it isn't mounted\n");
    }
    size_t count = 0;
    size_t cap = 0;
    entry_t *entries = NULL;
    long long total = 0;
    struct dirent *d;
    while ((d = readdir(dir)) != NULL) {
        if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
            continue;
        }
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 64;
            entry_t *grown = realloc(entries, ncap * sizeof(entry_t));
            if (grown == NULL) {
                break;
            }
            entries = grown;
            cap = ncap;
        }
        entry_t *e = &entries[count];
        e->name = strdup(d->d_name);
        if (e->name == NULL) {
            break;
        }
        e->dir = d->d_type == DT_DIR;
        e->size = 0;
        if (!e->dir) {
            char path[sizeof(s_full) + MAX_REL];
            struct stat st;
            snprintf(path, sizeof(path), "%s/%s", s_full, d->d_name);
            if (stat(path, &st) == 0) {
                e->size = st.st_size;
                total += st.st_size;
            }
        }
        count++;
    }
    closedir(dir);
    if (count > 1) {
        qsort(entries, count, sizeof(entry_t), cmp_entries);
    }

    out_begin();
    if (txt) {
        httpd_resp_set_type(req, "text/plain");
        for (size_t i = 0; i < count; i++) {
            out_printf(req, "%s\t%lld\t%c\n", entries[i].name, entries[i].size,
                       entries[i].dir ? 'd' : 'f');
        }
        free_entries(entries, count);
        return out_end(req);
    }

    char sz[24];
    char sz2[24];
    char sz3[24];
    httpd_resp_set_type(req, "text/html");
    out_str(req, PAGE_HEAD);
    out_printf(req, "<h2>SD card: %s</h2>", html_escape(s_rel));

    uint64_t card_total = 0;
    uint64_t card_free = 0;
    if (esp_vfs_fat_info(SD_ROOT, &card_total, &card_free) == ESP_OK) {
        out_printf(req, "<p>%u items, %s here. Card: %s free of %s.</p>", (unsigned)count,
                   human_size(total, sz, sizeof(sz)),
                   human_size((long long)card_free, sz2, sizeof(sz2)),
                   human_size((long long)card_total, sz3, sizeof(sz3)));
    } else {
        out_printf(req, "<p>%u items, %s here.</p>", (unsigned)count, human_size(total, sz, sizeof(sz)));
    }

    out_str(req, "<div class=bar>");
    if (strcmp(s_rel, "/") != 0) {
        out_str(req, "<a href='../'>&larr; up</a> &nbsp; ");
    }
    out_str(req, grid ? "<a href='./'>list only</a>" : "<a href='?view=grid'>show photos</a>");
    out_str(req, " &nbsp; <a href='/'>board status</a></div><div class=bar>"
                 "<button onclick='all(true)'>Select all</button>"
                 "<button onclick='all(false)'>Select none</button>"
                 "<button onclick='del(sel())'>Delete selected</button></div>"
                 "<table><tr><th></th><th>Name</th><th>Size</th><th></th></tr>");

    for (size_t i = 0; i < count; i++) {
        entry_t *e = &entries[i];
        url_encode(e->name);
        html_escape(e->name);
        if (e->dir) {
            out_printf(req, "<tr><td></td><td><a href=\"%s/\">%s/</a></td><td></td>"
                            "<td><button onclick=\"del(['%s/'])\">delete (if empty)</button></td></tr>",
                       s_enc, s_esc, s_enc);
            continue;
        }
        out_printf(req, "<tr><td><input type=checkbox class=f value=\"%s\"></td>"
                        "<td><a href=\"%s\">%s</a>", s_enc, s_enc, s_esc);
        size_t len = strlen(e->name);
        bool jpg = len > 4 && (strcasecmp(e->name + len - 4, ".jpg") == 0 ||
                               (len > 5 && strcasecmp(e->name + len - 5, ".jpeg") == 0));
        if (grid && jpg) {
            out_printf(req, "<a href=\"%s\"><img src=\"%s\" loading=lazy></a>", s_enc, s_enc);
        }
        out_printf(req, "</td><td class=r>%s</td><td><a href=\"%s?dl=1\">download</a> "
                        "<button onclick=\"del(['%s'])\">delete</button></td></tr>",
                   human_size(e->size, sz, sizeof(sz)), s_enc, s_enc);
    }
    out_str(req, "</table></body></html>");
    free_entries(entries, count);
    return out_end(req);
}

// ---------------------------------------------------------------- files

static const char *content_type_for(const char *name, bool *viewable)
{
    const char *dot = strrchr(name, '.');
    *viewable = true;
    if (dot) {
        if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) return "image/jpeg";
        if (!strcasecmp(dot, ".png")) return "image/png";
        if (!strcasecmp(dot, ".csv") || !strcasecmp(dot, ".txt") || !strcasecmp(dot, ".log")) {
            return "text/plain";
        }
        if (!strcasecmp(dot, ".json")) return "application/json";
    }
    *viewable = false;
    return "application/octet-stream";
}

static esp_err_t send_file(httpd_req_t *req, long long size)
{
    char val[4];
    bool dl = query_flag(req, "dl", val, sizeof(val));
    const char *base = strrchr(s_rel, '/') + 1;     // s_rel always starts with '/'
    bool viewable;
    httpd_resp_set_type(req, content_type_for(base, &viewable));
    if (dl || !viewable) {
        int n = snprintf(s_hdr, sizeof(s_hdr), "attachment; filename=\"");
        for (const char *c = base; *c && n + 3 < (int)sizeof(s_hdr); c++) {
            if (*c != '"') {
                s_hdr[n++] = *c;
            }
        }
        s_hdr[n++] = '"';
        s_hdr[n] = '\0';
        httpd_resp_set_hdr(req, "Content-Disposition", s_hdr);
    }

    FILE *f = fopen(s_full, "rb");
    if (f == NULL) {
        return reply(req, "500 Internal Server Error", "couldn't open the file\n");
    }
    char *buf = malloc(FILE_CHUNK);
    if (buf == NULL) {
        fclose(f);
        return reply(req, "500 Internal Server Error", "out of memory\n");
    }
    esp_err_t err = ESP_OK;
    size_t n;
    while ((n = fread(buf, 1, FILE_CHUNK, f)) > 0) {
        err = httpd_resp_send_chunk(req, buf, n);
        if (err != ESP_OK) {
            break;      // laptop went away mid-download
        }
    }
    fclose(f);
    free(buf);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    ESP_LOGI(TAG, "sent %s (%lld bytes)%s", s_rel, size, err == ESP_OK ? "" : " - interrupted");
    return err;
}

// ---------------------------------------------------------------- handlers

// GET /files, /files/, /files/<dir>/, /files/<file>
static esp_err_t files_get(httpd_req_t *req)
{
    if (strcspn(req->uri, "?#") == strlen(URL_PREFIX)) {
        return redirect(req, URL_PREFIX "/");
    }
    bool dir_url;
    if (!parse_path(req, &dir_url)) {
        return reply(req, "400 Bad Request", "bad path\n");
    }
    if (dir_url) {
        return list_dir(req);
    }
    struct stat st;
    if (stat(s_full, &st) != 0) {
        return reply(req, "404 Not Found", "no such file on the SD card\n");
    }
    if (S_ISDIR(st.st_mode)) {
        char loc[sizeof(s_enc) + 16];
        snprintf(loc, sizeof(loc), URL_PREFIX "%s/", url_encode(s_rel));
        return redirect(req, loc);
    }
    return send_file(req, st.st_size);
}

// DELETE /files/<file> or /files/<empty dir>/
static esp_err_t files_delete(httpd_req_t *req)
{
    bool dir_url;
    if (!parse_path(req, &dir_url)) {
        return reply(req, "400 Bad Request", "bad path\n");
    }
    if (strcmp(s_full, SD_ROOT) == 0) {
        return reply(req, "400 Bad Request", "can't delete the card itself\n");
    }
    struct stat st;
    if (stat(s_full, &st) != 0) {
        return reply(req, "404 Not Found", "no such file on the SD card\n");
    }
    int rc = S_ISDIR(st.st_mode) ? rmdir(s_full) : unlink(s_full);
    if (rc != 0) {
        ESP_LOGW(TAG, "couldn't delete %s", s_rel);
        return reply(req, "409 Conflict", S_ISDIR(st.st_mode) ? "folder isn't empty\n"
                                                              : "couldn't delete it\n");
    }
    ESP_LOGI(TAG, "deleted %s", s_rel);
    return reply(req, "200 OK", "deleted\n");
}

void sd_files_register(httpd_handle_t server)
{
    // "/files/?*" matches /files, /files/ and everything below (needs httpd_uri_match_wildcard).
    static const httpd_uri_t get = { .uri = URL_PREFIX "/?*", .method = HTTP_GET, .handler = files_get };
    static const httpd_uri_t del = { .uri = URL_PREFIX "/?*", .method = HTTP_DELETE, .handler = files_delete };
    httpd_register_uri_handler(server, &get);
    httpd_register_uri_handler(server, &del);
}
