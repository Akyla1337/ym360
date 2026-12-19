// A thin HTTP layer over libcurl's multi interface for the title's one network thread. Every transfer runs on the
// worker thread only (keeps mbedTLS single-threaded); the drawing thread never touches curl.
// One active MP3 stream (YmStream) may run concurrently inside the shared CURLM handle alongside API/cover/lyrics
// requests so playback starts as soon as the initial buffer fills while the UI stays responsive.
#ifndef YM_HTTP_H
#define YM_HTTP_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint8_t *data; // malloc'd body, NUL-terminated for text APIs; free with ym_buffer_free
	size_t len;
	int http_code; // 0 when the transport failed before a response
	char content_type[96]; // response MIME type, if the server sent one
	char error[192]; // curl's or the transfer's complaint, empty when fine
} YmBuffer;

typedef struct {
	volatile uint64_t done;
	volatile uint64_t total; // 0 while the server hasn't said
	volatile int cancel; // set to 1 from another thread to abort the transfer cleanly
	volatile int attempt; // optional 1-based retry counter (0 when unused)
	volatile int max_attempts;
} YmProgress;

// Reference-counted progressive download buffer shared between ym_http (producer on the worker thread) and player
// (consumer on the decode thread). Always lock `m` before reading/writing fields; lock order is player.m -> stream.m.
typedef struct YmStream {
	pthread_mutex_t m;
	pthread_cond_t data_cv; // broadcast whenever len grows, or eof/error/aborted flips to 1
	uint32_t id;
	int refcount;
	uint8_t *buf; // grown under `m` (pre-allocated when Content-Length is known)
	size_t len; // bytes downloaded so far
	size_t cap; // allocated bytes in buf
	size_t total; // Content-Length if known and sane, else 0
	int http_code;
	int eof; // 1 once the transfer finished cleanly
	int error; // 1 on transport/HTTP/OOM failure
	int aborted; // 1 when cancelled before completion
	char content_type[96];
	char error_msg[192];
} YmStream;

void ym_buffer_reset(YmBuffer *b);
void ym_buffer_free(YmBuffer *b);

// curl_global_init once at title start; the CA path before any request.
int ym_http_global_init(void);
void ym_http_global_cleanup(void);
void ym_http_set_ca(const char *path);

// Monotonic count of HTTP response body bytes received across all transfers (thread-safe).
uint64_t ym_http_total_rx_bytes(void);

// Formats the current UTC time as ISO-8601 ("YYYY-MM-DDTHH:MM:SS.000Z"), synced to the most recent HTTP Date
// response header (falling back to system time() when available). Thread-safe.
void ym_http_utc_iso(char *out, size_t cap);

// 0 with out->http_code set (200 is the caller's business), -1 with out->error set.
int ym_http_get(const char *url, const char *token, YmBuffer *out);
int ym_http_get_ex(const char *url, const char *token, const char *extra_header, YmBuffer *out,
	YmProgress *progress, long timeout_s);
int ym_http_post_form(const char *url, const char *form, YmBuffer *out);
int ym_http_post_form_auth(const char *url, const char *form, const char *token, YmBuffer *out);
int ym_http_post_form_ex(
	const char *url, const char *form, const char *token, YmBuffer *out, YmProgress *progress, long timeout_s);
int ym_http_post_json_ex(const char *url, const char *json, const char *token, const char *extra_header,
	YmBuffer *out, YmProgress *progress, long timeout_s);
// As get, with a progress meter and optional cancellation; progress may be NULL.
int ym_http_download(const char *url, const char *token, YmBuffer *out, YmProgress *progress);
int ym_http_download_timeout(
	const char *url, const char *token, YmBuffer *out, YmProgress *progress, long timeout_s);

// Stream lifecycle (refcount helpers & cancel/active are thread-safe).
YmStream *ym_stream_create(uint32_t id);
void ym_stream_retain(YmStream *s);
void ym_stream_release(YmStream *s);
void ym_stream_abort(YmStream *s);
void ym_stream_broadcast(YmStream *s);

// Worker-thread progressive stream controls (at most one active stream at a time).
int ym_http_stream_start(const char *url, YmStream *s);
int ym_http_stream_step(int timeout_ms); // returns 1 while a stream is still active, 0 otherwise
void ym_http_stream_stop_worker(void); // immediately tears down the active stream handle on the worker thread

// Thread-safe queries/cancellation safe to call from the UI or player thread.
void ym_http_stream_cancel(void);
int ym_http_stream_active(void);

#endif
