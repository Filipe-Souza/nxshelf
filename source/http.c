#include "http.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STREAM_BUF_SIZE (4u * 1024 * 1024)
#define SKIP_AHEAD_MAX (1u * 1024 * 1024) // forward gaps below this are read and dropped
#define MAX_RETRIES 6
#define STALL_TIMEOUT_MS 30000

static bool g_verify_tls = false;

bool http_global_init(bool verify_tls) {
    g_verify_tls = verify_tls;
    return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
}

void http_global_cleanup(void) { curl_global_cleanup(); }

static void apply_common(CURL *c, const char *url) {
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "nxshelf/1.0");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, g_verify_tls ? 1L : 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, g_verify_tls ? 2L : 0L);
    // Ask for the bytes as stored: a gzip'd range of a package would be useless.
    curl_easy_setopt(c, CURLOPT_HTTP_CONTENT_DECODING, 0L);
}

// ---------------------------------------------------------------- one-shot

static long g_get_timeout = 60;

void http_set_get_timeout(long seconds) { g_get_timeout = seconds; }

typedef struct {
    Buf *out;
    size_t max;
    bool overflow;
} GetCtx;

static size_t get_write(char *ptr, size_t size, size_t nmemb, void *ud) {
    GetCtx *g = ud;
    size_t n = size * nmemb;
    if (g->out->len + n > g->max) {
        g->overflow = true;
        return 0;
    }
    return buf_append(g->out, ptr, n) ? n : 0;
}

bool http_get(const char *url, Buf *out, size_t max_bytes, char **final_url, char *err, size_t errlen) {
    CURL *c = curl_easy_init();
    if (!c) {
        snprintf(err, errlen, "out of memory");
        return false;
    }
    char cerr[CURL_ERROR_SIZE] = "";
    GetCtx g = {out, max_bytes, false};
    out->len = 0;
    apply_common(c, url);
    curl_easy_setopt(c, CURLOPT_HTTP_CONTENT_DECODING, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, g_get_timeout);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, get_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &g);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, cerr);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (final_url) {
        char *eff = NULL;
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
        *final_url = strdup(eff ? eff : url);
    }
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        if (final_url) {
            free(*final_url);
            *final_url = NULL;
        }
        if (g.overflow)
            snprintf(err, errlen, "response larger than %u KB", (unsigned)(max_bytes / 1024));
        else if (rc == CURLE_HTTP_RETURNED_ERROR)
            snprintf(err, errlen, "server answered HTTP %ld", code);
        else
            snprintf(err, errlen, "%s", cerr[0] ? cerr : curl_easy_strerror(rc));
        return false;
    }
    return buf_terminate(out);
}

// ------------------------------------------------------------------ stream

struct HttpStream {
    char *url;
    CURLM *multi;
    CURL *easy;        // NULL when no transfer is open
    bool finished;     // transfer ended (cleanly or not); buffer may still hold data
    CURLcode result;   // valid when finished
    long http_code;
    bool paused;

    uint8_t *buf;      // bytes [head, tail) are valid and start at file offset pos
    size_t head, tail;
    uint64_t pos;      // file offset of buf[head]
    uint64_t start;    // file offset the open transfer began at

    int64_t total;     // -1 until learned from a response
    HttpCancelFn cancel;
    void *cancel_ctx;
    char err[256];
    char cerr[CURL_ERROR_SIZE];
};

static size_t stream_write(char *ptr, size_t size, size_t nmemb, void *ud) {
    HttpStream *s = ud;
    size_t n = size * nmemb;
    if (STREAM_BUF_SIZE - s->tail < n && s->head > 0) {
        memmove(s->buf, s->buf + s->head, s->tail - s->head);
        s->tail -= s->head;
        s->head = 0;
    }
    if (STREAM_BUF_SIZE - s->tail < n) {
        s->paused = true;
        return CURL_WRITEFUNC_PAUSE; // curl redelivers this chunk after unpause
    }
    memcpy(s->buf + s->tail, ptr, n);
    s->tail += n;
    return n;
}

// Learns the total size from "Content-Range: bytes a-b/total" or, for a
// request that started at 0, from Content-Length.
static size_t stream_header(char *ptr, size_t size, size_t nmemb, void *ud) {
    HttpStream *s = ud;
    size_t n = size * nmemb;
    char line[256];
    size_t m = n < sizeof line - 1 ? n : sizeof line - 1;
    memcpy(line, ptr, m);
    line[m] = 0;
    for (char *p = line; *p && *p != ':'; p++) *p = (char)tolower((unsigned char)*p);
    if (!strncmp(line, "content-range:", 14)) {
        const char *slash = strchr(line, '/');
        if (slash && isdigit((unsigned char)slash[1])) s->total = (int64_t)strtoull(slash + 1, NULL, 10);
    }
    return n;
}

HttpStream *http_stream_open(const char *url) {
    HttpStream *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->url = strdup(url);
    s->buf = malloc(STREAM_BUF_SIZE);
    s->multi = curl_multi_init();
    s->total = -1;
    if (!s->url || !s->buf || !s->multi) {
        http_stream_close(s);
        return NULL;
    }
    return s;
}

static void stream_stop(HttpStream *s) {
    if (s->easy) {
        curl_multi_remove_handle(s->multi, s->easy);
        curl_easy_cleanup(s->easy);
        s->easy = NULL;
    }
    s->finished = false;
    s->paused = false;
}

void http_stream_close(HttpStream *s) {
    if (!s) return;
    stream_stop(s);
    if (s->multi) curl_multi_cleanup(s->multi);
    free(s->buf);
    free(s->url);
    free(s);
}

void http_stream_set_cancel(HttpStream *s, HttpCancelFn fn, void *ctx) {
    s->cancel = fn;
    s->cancel_ctx = ctx;
}

const char *http_stream_error(const HttpStream *s) { return s->err; }

// Drops any open transfer and starts a new one at file offset off.
static bool stream_start(HttpStream *s, uint64_t off) {
    stream_stop(s);
    s->head = s->tail = 0;
    s->pos = s->start = off;
    s->cerr[0] = 0;
    s->easy = curl_easy_init();
    if (!s->easy) {
        snprintf(s->err, sizeof s->err, "out of memory");
        return false;
    }
    apply_common(s->easy, s->url);
    curl_easy_setopt(s->easy, CURLOPT_BUFFERSIZE, 512L * 1024);
    curl_easy_setopt(s->easy, CURLOPT_WRITEFUNCTION, stream_write);
    curl_easy_setopt(s->easy, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(s->easy, CURLOPT_HEADERFUNCTION, stream_header);
    curl_easy_setopt(s->easy, CURLOPT_HEADERDATA, s);
    curl_easy_setopt(s->easy, CURLOPT_ERRORBUFFER, s->cerr);
    // With RESUME_FROM curl itself fails the transfer (CURLE_RANGE_ERROR) if
    // the server ignores the Range header, instead of handing us wrong bytes.
    if (off > 0) curl_easy_setopt(s->easy, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)off);
    if (curl_multi_add_handle(s->multi, s->easy) != CURLM_OK) {
        curl_easy_cleanup(s->easy);
        s->easy = NULL;
        snprintf(s->err, sizeof s->err, "could not start transfer");
        return false;
    }
    return true;
}

// Runs the transfer a little. Returns false only if curl itself broke.
static bool stream_pump(HttpStream *s, int wait_ms) {
    if (!s->easy || s->finished) return true;
    if (s->paused && s->tail - s->head <= STREAM_BUF_SIZE / 2) {
        // Make the room contiguous before curl hands the chunk back.
        if (s->head > 0) {
            memmove(s->buf, s->buf + s->head, s->tail - s->head);
            s->tail -= s->head;
            s->head = 0;
        }
        s->paused = false;
        curl_easy_pause(s->easy, CURLPAUSE_CONT);
    }
    int running = 0;
    if (curl_multi_perform(s->multi, &running) != CURLM_OK) return false;
    CURLMsg *msg;
    int left;
    while ((msg = curl_multi_info_read(s->multi, &left))) {
        if (msg->msg == CURLMSG_DONE && msg->easy_handle == s->easy) {
            s->finished = true;
            s->result = msg->data.result;
            curl_easy_getinfo(s->easy, CURLINFO_RESPONSE_CODE, &s->http_code);
        }
    }
    // No Content-Range (a plain 200 from offset 0, or a server that only
    // sends Content-Length): the size is where we started plus the body length.
    if (s->total < 0 && (s->tail > s->head || (s->finished && s->result == CURLE_OK))) {
        curl_off_t len = -1;
        if (curl_easy_getinfo(s->easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &len) == CURLE_OK && len >= 0)
            s->total = (int64_t)s->start + (int64_t)len;
    }
    if (!s->finished && wait_ms > 0 && !s->paused) {
        int nfds = 0;
        curl_multi_wait(s->multi, NULL, 0, wait_ms, &nfds);
        if (nfds == 0) usleep(2000); // nothing to wait on yet (e.g. resolving)
    }
    return true;
}

static void describe_failure(HttpStream *s) {
    if (s->result == CURLE_HTTP_RETURNED_ERROR)
        snprintf(s->err, sizeof s->err, "server answered HTTP %ld", s->http_code);
    else if (s->result == CURLE_RANGE_ERROR)
        snprintf(s->err, sizeof s->err, "server does not support range requests");
    else if (s->result == CURLE_OK)
        snprintf(s->err, sizeof s->err, "read past the end of the file");
    else
        snprintf(s->err, sizeof s->err, "%s", s->cerr[0] ? s->cerr : curl_easy_strerror(s->result));
}

// A failure the server will repeat every time: do not burn retries on it.
static bool is_permanent(const HttpStream *s) {
    if (s->result == CURLE_OK || s->result == CURLE_RANGE_ERROR || s->result == CURLE_URL_MALFORMAT ||
        s->result == CURLE_UNSUPPORTED_PROTOCOL)
        return true;
    return s->result == CURLE_HTTP_RETURNED_ERROR && s->http_code >= 400 && s->http_code < 500 &&
           s->http_code != 408 && s->http_code != 429;
}

static bool cancelled(HttpStream *s) {
    if (s->cancel && s->cancel(s->cancel_ctx)) {
        snprintf(s->err, sizeof s->err, "cancelled");
        return true;
    }
    return false;
}

int64_t http_stream_size(HttpStream *s) {
    if (s->total >= 0) return s->total;
    s->err[0] = 0;
    if (!s->easy && !stream_start(s, 0)) return -1;
    uint64_t deadline = now_ms() + STALL_TIMEOUT_MS;
    while (s->total < 0) {
        if (!stream_pump(s, 50)) {
            snprintf(s->err, sizeof s->err, "transfer engine failure");
            break;
        }
        if (s->total >= 0) break;
        if (s->finished || s->tail > s->head) {
            // Response arrived but carried no usable length.
            if (s->finished && s->result != CURLE_OK)
                describe_failure(s);
            else
                snprintf(s->err, sizeof s->err, "server did not report the file size");
            break;
        }
        if (cancelled(s)) break;
        if (now_ms() > deadline) {
            snprintf(s->err, sizeof s->err, "timed out waiting for the server");
            break;
        }
    }
    return s->total;
}

bool http_stream_read_at(HttpStream *s, uint64_t off, void *buf, size_t len) {
    uint8_t *out = buf;
    int retries = 0;
    uint64_t last_progress = now_ms();
    s->err[0] = 0;

    while (len > 0) {
        if (!s->easy) {
            if (!stream_start(s, off)) return false;
            last_progress = now_ms();
        }
        size_t avail = s->tail - s->head;
        uint64_t buffered_end = s->pos + avail;

        if (off < s->pos || (off > buffered_end && (s->finished || off - buffered_end > SKIP_AHEAD_MAX))) {
            // Backwards, or too far ahead to be worth reading through.
            if (!stream_start(s, off)) return false;
            last_progress = now_ms();
            continue;
        }
        if (off > s->pos) {
            // Drop bytes before the requested offset (all of them if the
            // offset is a short hop beyond what has arrived so far).
            size_t skip = (off - s->pos) < avail ? (size_t)(off - s->pos) : avail;
            s->head += skip;
            s->pos += skip;
            avail -= skip;
        }
        if (s->head == s->tail) s->head = s->tail = 0;

        if (off == s->pos && avail > 0) {
            size_t n = len < avail ? len : avail;
            memcpy(out, s->buf + s->head, n);
            s->head += n;
            s->pos += n;
            out += n;
            off += n;
            len -= n;
            last_progress = now_ms();
            retries = 0;
            continue;
        }

        // Need more data from the network.
        if (s->finished) {
            describe_failure(s);
            if (is_permanent(s) || ++retries > MAX_RETRIES) return false;
            usleep(500000u * (unsigned)retries);
            if (cancelled(s)) return false;
            if (!stream_start(s, s->pos)) return false;
            last_progress = now_ms();
            continue;
        }
        size_t before = s->tail;
        if (!stream_pump(s, 100)) {
            snprintf(s->err, sizeof s->err, "transfer engine failure");
            return false;
        }
        if (s->tail != before || s->finished) last_progress = now_ms();
        if (cancelled(s)) return false;
        if (now_ms() - last_progress > STALL_TIMEOUT_MS) {
            snprintf(s->err, sizeof s->err, "no data received for %d seconds", STALL_TIMEOUT_MS / 1000);
            if (++retries > MAX_RETRIES) return false;
            if (!stream_start(s, s->pos)) return false;
            last_progress = now_ms();
        }
    }
    return true;
}

// ------------------------------------------------------------ async fetch

struct HttpFetch {
    CURLM *multi;
    CURL *easy;
    Buf body;
    GetCtx ctx;
    int state; // 0 running, 1 done, -1 failed
};

HttpFetch *http_fetch_start(const char *url, size_t max_bytes) {
    HttpFetch *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->multi = curl_multi_init();
    f->easy = curl_easy_init();
    if (!f->multi || !f->easy) {
        http_fetch_free(f);
        return NULL;
    }
    f->ctx = (GetCtx){&f->body, max_bytes, false};
    apply_common(f->easy, url);
    curl_easy_setopt(f->easy, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(f->easy, CURLOPT_WRITEFUNCTION, get_write);
    curl_easy_setopt(f->easy, CURLOPT_WRITEDATA, &f->ctx);
    if (curl_multi_add_handle(f->multi, f->easy) != CURLM_OK) {
        curl_easy_cleanup(f->easy);
        f->easy = NULL;
        http_fetch_free(f);
        return NULL;
    }
    return f;
}

int http_fetch_poll(HttpFetch *f) {
    if (f->state != 0) return f->state;
    int running = 0, left;
    if (curl_multi_perform(f->multi, &running) != CURLM_OK) return f->state = -1;
    CURLMsg *msg;
    while ((msg = curl_multi_info_read(f->multi, &left)))
        if (msg->msg == CURLMSG_DONE) f->state = msg->data.result == CURLE_OK ? 1 : -1;
    return f->state;
}

const Buf *http_fetch_body(const HttpFetch *f) { return &f->body; }

void http_fetch_free(HttpFetch *f) {
    if (!f) return;
    if (f->easy) {
        curl_multi_remove_handle(f->multi, f->easy);
        curl_easy_cleanup(f->easy);
    }
    if (f->multi) curl_multi_cleanup(f->multi);
    buf_free(&f->body);
    free(f);
}
