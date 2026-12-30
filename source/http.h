// HTTP access built on libcurl: a one-shot fetch for listings and a pull-style
// random-access stream for large package files.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

// Global init/teardown (wraps curl_global_*). verify_tls=false accepts
// self-signed certificates, which is the usual case for a home server.
bool http_global_init(bool verify_tls);
void http_global_cleanup(void);

// ---- access tokens
// Some libraries (NSP Indexer) only answer to holders of an access token.
// This names such a server, by any address on it, and the token to offer
// it. From then on a request that server refuses for lack of a session is
// repeated after signing in with the token, and requests to it carry the
// session. Nothing is sent to other servers. A NULL endpoint forgets it all.
void http_auth_configure(const char *endpoint, const char *token);
// Why the server would not let us in ("" if it did, or never asked).
const char *http_auth_problem(void);

// Fetches a whole (small) resource into out. Fails if it exceeds max_bytes.
// On failure a human-readable reason is written to err. If final_url is not
// NULL it receives the URL after redirects (malloc'd, caller frees).
bool http_get(const char *url, Buf *out, size_t max_bytes, char **final_url, char *err, size_t errlen);
// Overall time limit of http_get, 60 seconds unless changed.
void http_set_get_timeout(long seconds);
// HTTP status the last http_get ended with (0 if no answer arrived).
long http_last_status(void);

typedef struct HttpStream HttpStream;

// Called while the stream is waiting for data. Return true to abort the read.
typedef bool (*HttpCancelFn)(void *ctx);

HttpStream *http_stream_open(const char *url);
void http_stream_close(HttpStream *s);
void http_stream_set_cancel(HttpStream *s, HttpCancelFn fn, void *ctx);

// Total size of the remote file. Connects if it is not known yet.
// Returns -1 on failure.
int64_t http_stream_size(HttpStream *s);

// Reads exactly len bytes starting at off. Sequential reads continue on the
// open connection; anything else reopens it with a Range request. Network
// errors are retried from the current position a few times before giving up.
bool http_stream_read_at(HttpStream *s, uint64_t off, void *buf, size_t len);

// Reason for the last failure ("" if none).
const char *http_stream_error(const HttpStream *s);

// ---- non-blocking fetch of a small resource (used for artwork, so the UI
// keeps running while pictures arrive)
typedef struct HttpFetch HttpFetch;

HttpFetch *http_fetch_start(const char *url, size_t max_bytes);
// 0 = still running, 1 = finished and the body is ready, -1 = failed.
int http_fetch_poll(HttpFetch *f);
// Body of a finished fetch; owned by the fetch.
const Buf *http_fetch_body(const HttpFetch *f);
void http_fetch_free(HttpFetch *f);
