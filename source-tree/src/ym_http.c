#include "ym_http.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#ifdef __XSDK__
#include "xsdk/net.h"

// Raise XAM's startup socket pool and default per-socket buffers (max 63 KB; xsdk's weak default is 32/8/16/16).
// Kept outside main.c so libxsdk reads it before main() as the network stack initializes.
const XsdkNetworkLimits xsdk_network_limits = {
	.stream_sockets = 64,
	.datagram_sockets = 16,
	.receive_kb = 63,
	.send_kb = 63,
};
#endif

enum {
	YM_STREAM_INIT_CAP = 256 * 1024,
	YM_STREAM_MAX_BYTES = 64 * 1024 * 1024, // hard RAM safety cap for a single streamed track
	YM_SOCK_RCVBUF_BYTES = 255 * 1024, // XAM accepts up to 255 KB via SO_RCVBUF
	YM_MULTI_POLL_MS = 15, // curl-xenon builds with CURL_DISABLE_SOCKETPAIR (no curl_multi_wakeup)
};

static char ca_path[512];
static pthread_mutex_t rx_mutex;
static int rx_mutex_ready;
static uint64_t rx_total_bytes;
static int clock_synced;
static double clock_offset_s; // server UTC epoch seconds minus monotonic seconds

// Single shared multi handle and at most one concurrent progressive MP3 stream (owned strictly by the worker thread).
// g_stream_pub mirrors g_stream under rx_mutex only so ym_http_stream_cancel() can wake a waiting decoder immediately.
static CURLM *g_multi;
static CURL *g_stream_easy;
static YmStream *g_stream;
static YmStream *g_stream_pub;
static volatile int g_stream_cancel_req;
static volatile int g_stream_is_active;

void ym_buffer_reset(YmBuffer *b)
{
	free(b->data);
	b->data = NULL;
	b->len = 0;
	b->http_code = 0;
	b->content_type[0] = '\0';
	b->error[0] = '\0';
}

void ym_buffer_free(YmBuffer *b)
{
	ym_buffer_reset(b);
}

YmStream *ym_stream_create(uint32_t id)
{
	YmStream *const s = calloc(1, sizeof *s);
	if (!s)
		return NULL;
	pthread_mutex_init(&s->m, NULL);
	pthread_cond_init(&s->data_cv, NULL);
	s->id = id;
	s->refcount = 1;
	return s;
}

void ym_stream_retain(YmStream *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&s->m);
	s->refcount++;
	pthread_mutex_unlock(&s->m);
}

void ym_stream_release(YmStream *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&s->m);
	const int left = --s->refcount;
	pthread_mutex_unlock(&s->m);
	if (left <= 0) {
		pthread_cond_destroy(&s->data_cv);
		pthread_mutex_destroy(&s->m);
		free(s->buf);
		free(s);
	}
}

void ym_stream_abort(YmStream *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&s->m);
	s->aborted = 1;
	pthread_cond_broadcast(&s->data_cv);
	pthread_mutex_unlock(&s->m);
}

void ym_stream_broadcast(YmStream *s)
{
	if (!s)
		return;
	pthread_mutex_lock(&s->m);
	pthread_cond_broadcast(&s->data_cv);
	pthread_mutex_unlock(&s->m);
}

static CURLM *ensure_multi(void)
{
	if (!g_multi) {
		g_multi = curl_multi_init();
		if (g_multi)
			curl_multi_setopt(g_multi, CURLMOPT_MAXCONNECTS, 8L);
	}
	return g_multi;
}

int ym_http_global_init(void)
{
	if (!rx_mutex_ready) {
		pthread_mutex_init(&rx_mutex, NULL);
		rx_mutex_ready = 1;
	}
	pthread_mutex_lock(&rx_mutex);
	rx_total_bytes = 0;
	clock_synced = 0;
	clock_offset_s = 0.0;
	g_stream_pub = NULL;
	g_stream_cancel_req = 0;
	g_stream_is_active = 0;
	pthread_mutex_unlock(&rx_mutex);
	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
		return -1;
	return 0;
}

void ym_http_global_cleanup(void)
{
	ym_http_stream_stop_worker();
	if (g_multi) {
		curl_multi_cleanup(g_multi);
		g_multi = NULL;
	}
	curl_global_cleanup();
	if (rx_mutex_ready) {
		pthread_mutex_destroy(&rx_mutex);
		rx_mutex_ready = 0;
	}
}

void ym_http_set_ca(const char *path)
{
	snprintf(ca_path, sizeof ca_path, "%s", path ? path : "");
}

uint64_t ym_http_total_rx_bytes(void)
{
	if (!rx_mutex_ready)
		return 0;
	pthread_mutex_lock(&rx_mutex);
	const uint64_t v = rx_total_bytes;
	pthread_mutex_unlock(&rx_mutex);
	return v;
}

static void add_rx_bytes(size_t bytes)
{
	if (bytes > 0 && rx_mutex_ready) {
		pthread_mutex_lock(&rx_mutex);
		rx_total_bytes += (uint64_t)bytes;
		pthread_mutex_unlock(&rx_mutex);
	}
}

static double mono_seconds(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0.0;
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// Howard Hinnant's civil calendar conversions (days relative to 1970-01-01).
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
	y -= (m <= 2u) ? 1 : 0;
	const int era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = (unsigned)(y - era * 400);
	const unsigned doy = (153u * (m > 2u ? m - 3u : m + 9u) + 2u) / 5u + d - 1u;
	const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
	return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y_out, unsigned *m_out, unsigned *d_out)
{
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = (unsigned)(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
	int y = (int)yoe + (int)era * 400;
	const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
	const unsigned mp = (5u * doy + 2u) / 153u;
	const unsigned d = doy - (153u * mp + 2u) / 5u + 1u;
	const unsigned m = mp + (mp < 10u ? 3u : -9u);
	y += (m <= 2u) ? 1 : 0;
	*y_out = y;
	*m_out = m;
	*d_out = d;
}

static int parse_http_date_epoch(const char *val, int64_t *epoch_out)
{
	// RFC 7231 IMF-fixdate: "Sun, 06 Nov 1994 08:49:37 GMT"
	while (*val == ' ' || *val == '\t')
		val++;
	const char *comma = strchr(val, ',');
	if (comma)
		val = comma + 1;
	while (*val == ' ' || *val == '\t')
		val++;
	unsigned day = 0, hour = 0, min = 0, sec = 0;
	int year = 0;
	char mon[8] = { 0 };
	if (sscanf(val, "%u %3[A-Za-z] %d %u:%u:%u", &day, mon, &year, &hour, &min, &sec) != 6)
		return 0;
	if (year < 2020 || year > 2100 || day < 1u || day > 31u || hour > 23u || min > 59u || sec > 60u)
		return 0;
	if (sec == 60u)
		sec = 59u;
	static const char *const months[12] = {
		"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec",
	};
	char low[4];
	for (int i = 0; i < 3; i++)
		low[i] = (char)tolower((unsigned char)mon[i]);
	low[3] = '\0';
	unsigned m = 0;
	for (unsigned i = 0; i < 12u; i++) {
		if (strcmp(low, months[i]) == 0) {
			m = i + 1u;
			break;
		}
	}
	if (m == 0u)
		return 0;
	const int64_t days = days_from_civil(year, m, day);
	*epoch_out = days * 86400 + (int64_t)hour * 3600 + (int64_t)min * 60 + (int64_t)sec;
	return 1;
}

static size_t header_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
	(void)userdata;
	const size_t total = size * nitems;
	if (total >= 6 && total < 120 && tolower((unsigned char)buffer[0]) == 'd' &&
		tolower((unsigned char)buffer[1]) == 'a' && tolower((unsigned char)buffer[2]) == 't' &&
		tolower((unsigned char)buffer[3]) == 'e' && buffer[4] == ':') {
		char line[128];
		memcpy(line, buffer + 5, total - 5);
		line[total - 5] = '\0';
		int64_t epoch = 0;
		if (parse_http_date_epoch(line, &epoch) && rx_mutex_ready) {
			const double off = (double)epoch - mono_seconds();
			pthread_mutex_lock(&rx_mutex);
			clock_offset_s = off;
			clock_synced = 1;
			pthread_mutex_unlock(&rx_mutex);
		}
	}
	return total;
}

static int hdr_starts_with_ci(const char *buf, size_t len, const char *prefix)
{
	const size_t plen = strlen(prefix);
	if (len < plen)
		return 0;
	for (size_t i = 0; i < plen; i++)
		if (tolower((unsigned char)buf[i]) != tolower((unsigned char)prefix[i]))
			return 0;
	return 1;
}

static size_t stream_header_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
	YmStream *const s = userdata;
	const size_t total = header_cb(buffer, size, nitems, NULL);
	if (!s || total == 0)
		return total;
	// Reset length/content-type on redirect hop headers ("HTTP/...").
	if (total >= 5 && memcmp(buffer, "HTTP/", 5) == 0) {
		pthread_mutex_lock(&s->m);
		s->total = 0;
		s->content_type[0] = '\0';
		pthread_mutex_unlock(&s->m);
		return total;
	}
	if (total < 120 && hdr_starts_with_ci(buffer, total, "content-length:")) {
		char line[128];
		const size_t copy = total - 15;
		memcpy(line, buffer + 15, copy);
		line[copy] = '\0';
		char *end = NULL;
		const unsigned long long cl = strtoull(line, &end, 10);
		if (end != line && cl > 0 && cl <= (unsigned long long)YM_STREAM_MAX_BYTES) {
			pthread_mutex_lock(&s->m);
			s->total = (size_t)cl;
			pthread_mutex_unlock(&s->m);
		}
	}
	return total;
}

static size_t stream_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	YmStream *const s = userdata;
	const size_t bytes = size * nmemb;
	if (!s || bytes == 0)
		return bytes;
	add_rx_bytes(bytes);
	if (g_stream_cancel_req)
		return 0;
	// Capture HTTP status/type once body starts arriving (after any redirect chain).
	long code = 0;
	if (g_stream_easy)
		curl_easy_getinfo(g_stream_easy, CURLINFO_RESPONSE_CODE, &code);
	pthread_mutex_lock(&s->m);
	if (s->aborted || s->error) {
		pthread_mutex_unlock(&s->m);
		return 0;
	}
	if (code > 0 && s->http_code == 0)
		s->http_code = (int)code;
	if (s->http_code >= 400) {
		s->error = 1;
		snprintf(s->error_msg, sizeof s->error_msg, "HTTP %d", s->http_code);
		pthread_cond_broadcast(&s->data_cv);
		pthread_mutex_unlock(&s->m);
		return 0;
	}
	if (bytes > (size_t)YM_STREAM_MAX_BYTES || s->len > (size_t)YM_STREAM_MAX_BYTES - bytes) {
		s->error = 1;
		snprintf(s->error_msg, sizeof s->error_msg, "stream exceeds size limit");
		pthread_cond_broadcast(&s->data_cv);
		pthread_mutex_unlock(&s->m);
		return 0;
	}
	const size_t need = s->len + bytes;
	if (need > s->cap) {
		size_t next_cap = s->cap ? s->cap * 2u : (size_t)YM_STREAM_INIT_CAP;
		if (s->total >= need && s->total <= (size_t)YM_STREAM_MAX_BYTES)
			next_cap = s->total;
		if (next_cap < need)
			next_cap = need;
		if (next_cap > (size_t)YM_STREAM_MAX_BYTES)
			next_cap = (size_t)YM_STREAM_MAX_BYTES;
		uint8_t *const grown = realloc(s->buf, next_cap);
		if (!grown) {
			s->error = 1;
			snprintf(s->error_msg, sizeof s->error_msg, "out of memory");
			pthread_cond_broadcast(&s->data_cv);
			pthread_mutex_unlock(&s->m);
			return 0;
		}
		s->buf = grown;
		s->cap = next_cap;
	}
	memcpy(s->buf + s->len, ptr, bytes);
	s->len = need;
	if (s->total > 0 && s->len > s->total)
		s->total = s->len;
	pthread_cond_broadcast(&s->data_cv);
	pthread_mutex_unlock(&s->m);
	return bytes;
}

static int sockopt_cb(void *clientp, curl_socket_t curlfd, curlsocktype purpose)
{
	(void)clientp;
	if (purpose == CURLSOCKTYPE_IPCXN) {
		const int rcv = YM_SOCK_RCVBUF_BYTES;
		(void)setsockopt((int)curlfd, SOL_SOCKET, SO_RCVBUF, &rcv, (socklen_t)sizeof rcv);
	}
	return CURL_SOCKOPT_OK;
}

void ym_http_utc_iso(char *out, size_t cap)
{
	if (!out || cap == 0)
		return;
	double now_utc = 0.0;
	int synced = 0;
	if (rx_mutex_ready) {
		pthread_mutex_lock(&rx_mutex);
		synced = clock_synced;
		if (synced)
			now_utc = mono_seconds() + clock_offset_s;
		pthread_mutex_unlock(&rx_mutex);
	}
	if (!synced) {
		const time_t t = time(NULL);
		now_utc = (t >= (time_t)1577836800) ? (double)t : 1704067200.0;
	}
	if (now_utc < 0.0)
		now_utc = 0.0;
	const int64_t whole = (int64_t)now_utc;
	int ms = (int)((now_utc - (double)whole) * 1000.0);
	if (ms < 0)
		ms = 0;
	else if (ms > 999)
		ms = 999;
	const int64_t days = whole / 86400;
	const int64_t sod = whole % 86400;
	int y = 1970;
	unsigned m = 1, d = 1;
	civil_from_days(days, &y, &m, &d);
	const unsigned hh = (unsigned)(sod / 3600);
	const unsigned mm = (unsigned)((sod % 3600) / 60);
	const unsigned ss = (unsigned)(sod % 60);
	snprintf(out, cap, "%04d-%02u-%02uT%02u:%02u:%02u.%03dZ", y, m, d, hh, mm, ss, ms);
}

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	YmBuffer *const out = userdata;
	const size_t bytes = size * nmemb;
	add_rx_bytes(bytes);
	uint8_t *const grown = realloc(out->data, out->len + bytes + 1);
	if (!grown)
		return 0; // curl sees a short write and fails the transfer
	out->data = grown;
	memcpy(out->data + out->len, ptr, bytes);
	out->len += bytes;
	out->data[out->len] = '\0';
	return bytes;
}

static int progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
	(void)ultotal;
	(void)ulnow;
	YmProgress *const p = clientp;
	if (p) {
		p->done = (uint64_t)dlnow;
		p->total = (uint64_t)dltotal;
		if (p->cancel)
			return 1;
	}
	return 0;
}

static void setup_base(CURL *curl, int big_rcvbuf)
{
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "ym360/0.1 (Xbox 360 homebrew)");
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	if (big_rcvbuf)
		curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);
	if (ca_path[0])
		curl_easy_setopt(curl, CURLOPT_CAINFO, ca_path);
}

static void setup_common(CURL *curl, YmBuffer *out, int big_rcvbuf)
{
	setup_base(curl, big_rcvbuf);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
	curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
}

static void finish_stream_worker(int aborted, CURLcode rc)
{
	if (!g_stream_easy)
		return;
	CURL *const easy = g_stream_easy;
	YmStream *const s = g_stream;
	g_stream_easy = NULL;
	g_stream = NULL;
	if (rx_mutex_ready) {
		pthread_mutex_lock(&rx_mutex);
		g_stream_pub = NULL;
		g_stream_cancel_req = 0;
		g_stream_is_active = 0;
		pthread_mutex_unlock(&rx_mutex);
	} else {
		g_stream_pub = NULL;
		g_stream_cancel_req = 0;
		g_stream_is_active = 0;
	}
	long code = 0;
	char *ct = NULL;
	curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
	if (curl_easy_getinfo(easy, CURLINFO_CONTENT_TYPE, &ct) != CURLE_OK)
		ct = NULL;
	if (g_multi)
		curl_multi_remove_handle(g_multi, easy);
	curl_easy_cleanup(easy);

	if (s) {
		pthread_mutex_lock(&s->m);
		if (code > 0)
			s->http_code = (int)code;
		if (ct && ct[0])
			snprintf(s->content_type, sizeof s->content_type, "%s", ct);
		if (aborted || s->aborted) {
			s->aborted = 1;
		} else if (!s->error && rc == CURLE_OK && (s->http_code == 200 || s->http_code == 206) && s->len > 0) {
			s->total = s->len;
			s->eof = 1;
		} else if (!s->error) {
			s->error = 1;
			if (rc != CURLE_OK)
				snprintf(s->error_msg, sizeof s->error_msg, "%s", curl_easy_strerror(rc));
			else if (s->http_code != 200 && s->http_code != 206)
				snprintf(s->error_msg, sizeof s->error_msg, "HTTP %d", s->http_code);
			else
				snprintf(s->error_msg, sizeof s->error_msg, "empty stream");
		}
		pthread_cond_broadcast(&s->data_cv);
		pthread_mutex_unlock(&s->m);
		ym_stream_release(s);
	}
}

void ym_http_stream_stop_worker(void)
{
	finish_stream_worker(1, CURLE_ABORTED_BY_CALLBACK);
}

void ym_http_stream_cancel(void)
{
	YmStream *s = NULL;
	if (rx_mutex_ready) {
		pthread_mutex_lock(&rx_mutex);
		if (g_stream_pub) {
			g_stream_cancel_req = 1;
			s = g_stream_pub;
			ym_stream_retain(s);
		}
		pthread_mutex_unlock(&rx_mutex);
	} else if (g_stream_pub) {
		g_stream_cancel_req = 1;
		s = g_stream_pub;
		ym_stream_retain(s);
	}
	if (s) {
		ym_stream_abort(s);
		ym_stream_release(s);
	}
}

int ym_http_stream_active(void)
{
	if (!rx_mutex_ready)
		return g_stream_is_active ? 1 : 0;
	pthread_mutex_lock(&rx_mutex);
	const int active = g_stream_is_active ? 1 : 0;
	pthread_mutex_unlock(&rx_mutex);
	return active;
}

int ym_http_stream_start(const char *url, YmStream *s)
{
	if (!url || !url[0] || !s)
		return -1;
	ym_http_stream_stop_worker();
	CURLM *const multi = ensure_multi();
	if (!multi)
		return -1;
	CURL *const easy = curl_easy_init();
	if (!easy)
		return -1;
	setup_base(easy, 1);
	curl_easy_setopt(easy, CURLOPT_URL, url);
	curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, stream_write_cb);
	curl_easy_setopt(easy, CURLOPT_WRITEDATA, s);
	curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, stream_header_cb);
	curl_easy_setopt(easy, CURLOPT_HEADERDATA, s);
	curl_easy_setopt(easy, CURLOPT_TIMEOUT, 600L);
	curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
	curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 25L);

	ym_stream_retain(s);
	if (rx_mutex_ready) {
		pthread_mutex_lock(&rx_mutex);
		g_stream_cancel_req = 0;
		g_stream_pub = s;
		g_stream_is_active = 1;
		pthread_mutex_unlock(&rx_mutex);
	} else {
		g_stream_cancel_req = 0;
		g_stream_pub = s;
		g_stream_is_active = 1;
	}
	g_stream = s;
	g_stream_easy = easy;

	if (curl_multi_add_handle(multi, easy) != CURLM_OK) {
		finish_stream_worker(0, CURLE_FAILED_INIT);
		return -1;
	}
	int running = 0;
	(void)curl_multi_perform(multi, &running);
	return 0;
}

static void drain_multi_info(CURL *watch, int *watch_done, CURLcode *watch_rc)
{
	if (!g_multi)
		return;
	int queued = 0;
	CURLMsg *msg = NULL;
	while ((msg = curl_multi_info_read(g_multi, &queued)) != NULL) {
		if (msg->msg != CURLMSG_DONE)
			continue;
		if (msg->easy_handle == g_stream_easy) {
			finish_stream_worker(g_stream_cancel_req ? 1 : 0, msg->data.result);
		} else if (watch && msg->easy_handle == watch) {
			if (watch_rc)
				*watch_rc = msg->data.result;
			if (watch_done)
				*watch_done = 1;
		}
	}
}

int ym_http_stream_step(int timeout_ms)
{
	if (!g_stream_easy || !g_multi)
		return 0;
	if (g_stream_cancel_req) {
		finish_stream_worker(1, CURLE_ABORTED_BY_CALLBACK);
		return 0;
	}
	int running = 0;
	(void)curl_multi_perform(g_multi, &running);
	if (g_stream_cancel_req) {
		finish_stream_worker(1, CURLE_ABORTED_BY_CALLBACK);
		return 0;
	}
	drain_multi_info(NULL, NULL, NULL);
	if (g_stream_easy && running > 0 && timeout_ms > 0)
		(void)curl_multi_poll(g_multi, NULL, 0, timeout_ms, NULL);
	return g_stream_easy != NULL ? 1 : 0;
}

static int perform(const char *url, const char *token, const char *body_data, const char *content_type_hdr,
	const char *extra_header, YmBuffer *out, YmProgress *progress, long timeout_s, int big_rcvbuf)
{
	ym_buffer_reset(out);
	CURLM *const multi = ensure_multi();
	if (!multi) {
		snprintf(out->error, sizeof out->error, "curl_multi_init failed");
		return -1;
	}
	CURL *const curl = curl_easy_init();
	if (!curl) {
		snprintf(out->error, sizeof out->error, "curl_easy_init failed");
		return -1;
	}
	struct curl_slist *headers = NULL;
	setup_common(curl, out, big_rcvbuf);
	curl_easy_setopt(curl, CURLOPT_URL, url);
	if (timeout_s >= 0)
		curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_s);
	if (token && token[0]) {
		char line[600];
		snprintf(line, sizeof line, "Authorization: OAuth %s", token);
		headers = curl_slist_append(headers, line);
		headers = curl_slist_append(headers, "Accept: application/json");
	}
	if (extra_header && extra_header[0])
		headers = curl_slist_append(headers, extra_header);
	if (body_data) {
		curl_easy_setopt(curl, CURLOPT_POST, 1L);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_data);
		if (content_type_hdr && content_type_hdr[0])
			headers = curl_slist_append(headers, content_type_hdr);
	}
	if (progress) {
		curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
		curl_easy_setopt(curl, CURLOPT_XFERINFODATA, progress);
		progress->done = 0;
		progress->total = 0;
	}
	if (headers)
		curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

	CURLcode rc = CURLE_OK;
	int done = 0;
	const CURLMcode add_mc = curl_multi_add_handle(multi, curl);
	if (add_mc != CURLM_OK) {
		snprintf(out->error, sizeof out->error, "curl_multi_add_handle: %s", curl_multi_strerror(add_mc));
		curl_slist_free_all(headers);
		curl_easy_cleanup(curl);
		return -1;
	}

	while (!done) {
		if (progress && progress->cancel) {
			rc = CURLE_ABORTED_BY_CALLBACK;
			break;
		}
		if (g_stream_easy && g_stream_cancel_req)
			finish_stream_worker(1, CURLE_ABORTED_BY_CALLBACK);
		int running = 0;
		const CURLMcode mc = curl_multi_perform(multi, &running);
		if (mc != CURLM_OK) {
			rc = CURLE_RECV_ERROR;
			snprintf(out->error, sizeof out->error, "%s", curl_multi_strerror(mc));
			break;
		}
		drain_multi_info(curl, &done, &rc);
		if (done)
			break;
		if (progress && progress->cancel) {
			rc = CURLE_ABORTED_BY_CALLBACK;
			break;
		}
		if (running > 0) {
			(void)curl_multi_poll(multi, NULL, 0, YM_MULTI_POLL_MS, NULL);
		} else {
			drain_multi_info(curl, &done, &rc);
			if (!done) {
				rc = CURLE_RECV_ERROR;
				break;
			}
		}
	}

	long code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
	out->http_code = (int)code;
	char *content_type = NULL;
	if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type) == CURLE_OK && content_type)
		snprintf(out->content_type, sizeof out->content_type, "%s", content_type);
	curl_multi_remove_handle(multi, curl);
	if (rc != CURLE_OK) {
		if (!out->error[0])
			snprintf(out->error, sizeof out->error, "%s", curl_easy_strerror(rc));
		curl_slist_free_all(headers);
		curl_easy_cleanup(curl);
		return -1;
	}
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);
	return 0;
}

static const char CT_FORM[] = "Content-Type: application/x-www-form-urlencoded";
static const char CT_JSON[] = "Content-Type: application/json";

int ym_http_get(const char *url, const char *token, YmBuffer *out)
{
	return perform(url, token, NULL, NULL, NULL, out, NULL, 30, 0);
}

int ym_http_get_ex(const char *url, const char *token, const char *extra_header, YmBuffer *out,
	YmProgress *progress, long timeout_s)
{
	return perform(url, token, NULL, NULL, extra_header, out, progress, timeout_s, 0);
}

int ym_http_post_form(const char *url, const char *form, YmBuffer *out)
{
	return perform(url, NULL, form, CT_FORM, NULL, out, NULL, 30, 0);
}

int ym_http_post_form_auth(const char *url, const char *form, const char *token, YmBuffer *out)
{
	return perform(url, token, form, CT_FORM, NULL, out, NULL, 30, 0);
}

int ym_http_post_form_ex(
	const char *url, const char *form, const char *token, YmBuffer *out, YmProgress *progress, long timeout_s)
{
	return perform(url, token, form, CT_FORM, NULL, out, progress, timeout_s, 0);
}

int ym_http_post_json_ex(const char *url, const char *json, const char *token, const char *extra_header,
	YmBuffer *out, YmProgress *progress, long timeout_s)
{
	return perform(url, token, json, CT_JSON, extra_header, out, progress, timeout_s, 0);
}

int ym_http_download(const char *url, const char *token, YmBuffer *out, YmProgress *progress)
{
	return perform(url, token, NULL, NULL, NULL, out, progress, 600, 1);
}

int ym_http_download_timeout(
	const char *url, const char *token, YmBuffer *out, YmProgress *progress, long timeout_s)
{
	return perform(url, token, NULL, NULL, NULL, out, progress, timeout_s, 0);
}
